// “安装” —— 从“文件”或 Safari 点开 .ipa 后，显示信息并安装未加密的应用。
// 端口的蓝色外观。真机用 MacBook 上的 iPhone SDK 编译（见 build-installer.sh），此处不能编译验证。
//
// 已写：文档类型接收、导入（import_file.c）、界面（文件名/应用名/版本/大小/“加密：无法安装”/进度，
//       分开显示“已导入”“已安装”“能否启动”）、
//       校验前端（调用后端对解包后的每个 Mach-O 跑 macho_scan，拒绝 cryptid=1）。
// 待做（后端）：解包 .ipa、驱动 MobileInstallation/LSApplicationWorkspace 登记到主屏幕。
//       见 src/apps/README.md。设备上无法在运行时加信任列表（内核锁定后只读，见 PROGRESS），
//       所以后端要么走 AppSync 式的 installd/amfid 挂钩，要么应用的 CDHash 已在启动信任表里。
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include "import_file.h"
#include "macho_scan.h"

// 端口的蓝（与锁屏、内置应用的色调一致）
static UIColor *PortBlue(void) { return [UIColor colorWithRed:0.0 green:0.33 blue:0.80 alpha:1.0]; }

// 后端：解包 .ipa 到临时目录，对每个 Mach-O 调用 macho_scan，全部通过则交给系统安装器登记。
// 返回是否成功；失败时 error 写明原因。实现见 README（gts7l-appinst / AppSync 层）。
extern BOOL Gts7lInstallIPA(NSString *ipaPath, void (^progress)(float), NSError **error);

// 后端还没有写。先用这个弱定义，应用可以编译，也不会谎报已安装；有了真正的后端，链接时会取代它
__attribute__((weak)) BOOL Gts7lInstallIPA(__unused NSString *ipaPath, __unused void (^progress)(float), NSError **error) {
    if (error) {
        *error = [NSError errorWithDomain:@"gts7l.missing" code:1 userInfo:@{NSLocalizedDescriptionKey: @"这个版本还没有安装功能"}];
    }
    return NO;
}

// 导入到这里，后端从这里安装（也便于计算机侧放入的 .ipa 共用同一路径）
static NSString *const Folder = @"/var/mobile/Media/Install";

// 一次导入。task 和 progress 在后台线程和主线程之间传递：task 只用 import_file.h 的函数改，progress 是原子的
@interface Job : NSObject {
@public
    struct import_task task;
}
@property(atomic, copy) void (^progress)(float);
@property(nonatomic) int percent;
@end
@implementation Job
@end

static void Copied(void *context, uint64_t done, uint64_t total) {
    Job *job = (__bridge Job *)context;
    int percent = total ? (int)(done * 100 / total) : 100;
    if (percent != job.percent) {
        job.percent = percent;
        job.progress(percent / 100.0f);
    }
}

static NSString *ImportProblem(enum import_result result) {
    switch (result) {
        case IMPORT_OK: return nil;
        case IMPORT_BAD_NAME: return @"文件名不能用";
        case IMPORT_SOURCE: return @"文件读不完整";
        case IMPORT_SPACE: return @"空间不足";
        case IMPORT_WRITE: return @"写入出错";
        case IMPORT_MISMATCH: return @"写入后与原文件不同";
        case IMPORT_CANCELLED: return @"已取消";
    }
    return @"未知原因";
}

@interface RootVC : UIViewController
@property(nonatomic, strong) UILabel *heading, *fileName, *appName, *version, *size, *imported, *installed, *launchable;
@property(nonatomic, strong) UIProgressView *progress;
@property(nonatomic, strong) UIButton *cancel;
@property(nonatomic, strong) Job *job;                 // 正在显示的一次；以前的结果不再更新界面
@property(nonatomic, strong) dispatch_queue_t queue;   // 依次进行，不同时写同一个文件夹
@end

@implementation RootVC
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = PortBlue();
    UIStackView *stack = [[UIStackView alloc] init];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 12;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
        [stack.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor constant:40],
        [stack.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor constant:-40],
    ]];
    UILabel *(^row)(UIFont *) = ^UILabel *(UIFont *font) {
        UILabel *l = [[UILabel alloc] init];
        l.textColor = [UIColor whiteColor];
        l.font = font;
        l.numberOfLines = 0;
        [stack addArrangedSubview:l];
        return l;
    };
    self.queue = dispatch_queue_create("org.unixnu.gts7l.installer", DISPATCH_QUEUE_SERIAL);
    self.heading = row([UIFont boldSystemFontOfSize:28]);
    self.heading.text = @"安装应用";
    self.fileName = row([UIFont systemFontOfSize:17]);
    self.appName = row([UIFont boldSystemFontOfSize:20]);
    self.version = row([UIFont systemFontOfSize:15]);
    self.size = row([UIFont systemFontOfSize:15]);
    self.imported = row([UIFont systemFontOfSize:16]);
    self.installed = row([UIFont systemFontOfSize:16]);
    self.launchable = row([UIFont systemFontOfSize:16]);
    self.progress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    self.progress.progressTintColor = [UIColor whiteColor];
    [stack addArrangedSubview:self.progress];
    self.cancel = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.cancel setTitle:@"取消" forState:UIControlStateNormal];
    [self.cancel setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [self.cancel addTarget:self action:@selector(stop) forControlEvents:UIControlEventTouchUpInside];
    self.cancel.hidden = YES;
    [stack addArrangedSubview:self.cancel];
}

- (enum import_step)cancelJob {
    Job *job = self.job;
    return job ? import_cancel(&job->task) : IMPORT_STOPPED;
}

- (void)stop {
    self.cancel.hidden = YES;
    enum import_step step = [self cancelJob];
    if (step == IMPORT_STOPPED) {
        self.imported.text = @"导入：正在取消…";
        return;
    }
    // 改名期间还不知道成不成，结果由后台做完以后显示
    self.imported.text = step == IMPORT_FINISHING_ONLY ? @"导入：正在完成…" : @"导入：已经导入，来不及取消";
    if (step == IMPORT_ONLY || step == IMPORT_FINISHING_ONLY) {
        self.installed.text = @"安装：已取消";
    }
}

- (void)present:(NSURL *)url {
    [self loadViewIfNeeded];
    [self cancelJob];       // 又点开一个文件：前一个还在复制就停下，已经导入就不再安装
    Job *job = [[Job alloc] init];
    self.job = job;
    __weak RootVC *weak = self;
    // 在主线程更新界面，只更新现在显示的这一次
    void (^show)(void (^)(RootVC *)) = ^(void (^change)(RootVC *)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            RootVC *controller = weak;
            if (controller && controller.job == job) {
                change(controller);
            }
        });
    };
    job.progress = ^(float p) { show(^(RootVC *c) { [c.progress setProgress:p animated:YES]; }); };

    NSString *name = url.lastPathComponent;
    self.fileName.text = name;
    self.appName.text = @"…";
    self.version.text = self.size.text = nil;
    self.imported.text = @"导入：正在复制…";
    self.installed.text = @"安装：还没有";
    self.launchable.text = @"能否启动：还不知道";
    self.progress.progress = 0;
    self.cancel.hidden = NO;

    dispatch_async(self.queue, ^{
        BOOL scoped = [url startAccessingSecurityScopedResource];
        NSNumber *bytes = nil;
        [url getResourceValue:&bytes forKey:NSURLFileSizeKey error:nil];
        show(^(RootVC *c) {
            c.size.text = [NSString stringWithFormat:@"大小：%@",
                [NSByteCountFormatter stringFromByteCount:bytes.longLongValue countStyle:NSByteCountFormatterCountStyleFile]];
        });
        [[NSFileManager defaultManager] createDirectoryAtPath:Folder withIntermediateDirectories:YES attributes:nil error:nil];
        // 复制成功并核对过才换掉同名的旧文件；取消、空间不足等情况下旧文件不变
        enum import_result result = import_file(url.fileSystemRepresentation, Folder.fileSystemRepresentation, name.fileSystemRepresentation,
                                                &job->task, Copied, (__bridge void *)job);
        if (scoped) {
            [url stopAccessingSecurityScopedResource];
        }
        NSString *problem = ImportProblem(result);
        BOOL install = import_begin_install(&job->task);    // 导入之后才取消的，到这里停下
        show(^(RootVC *c) {
            c.cancel.hidden = YES;
            if (problem) {
                c.imported.text = [NSString stringWithFormat:@"导入：没有完成，%@。原来的同名文件不变", problem];
                c.installed.text = @"安装：没有进行";
            } else {
                c.imported.text = install ? @"导入：已经导入并核对" : @"导入：已经导入并核对，来不及取消";
                c.installed.text = install ? @"安装：正在检查…" : @"安装：已取消";
            }
        });
        if (!install) {
            job.progress = nil;     // 它和 job 互相引用，用完要断开
            return;
        }

        NSError *err = nil;
        BOOL done = Gts7lInstallIPA([Folder stringByAppendingPathComponent:name], job.progress, &err);
        job.progress = nil;
        NSString *text;
        if (done) {
            text = @"安装：已完成";
        } else if ([err.domain isEqualToString:@"gts7l.encrypted"]) {
            text = @"安装：不能安装，应用加密了（不支持受 FairPlay 保护的应用）";
        } else {
            text = [@"安装：没有完成，" stringByAppendingString:err ? err.localizedDescription : @"原因未知"];
        }
        show(^(RootVC *c) {
            c.installed.text = text;
            // 装好不等于能启动：内核只运行启动镜像的信任列表里有的程序，这里查不到那份列表
            c.launchable.text = done ? @"能否启动：制作启动镜像时加入过它的才可以" : @"能否启动：还没有安装";
        });
    });
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) RootVC *root;
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.root = [[RootVC alloc] init];
    self.window.rootViewController = self.root;
    [self.window makeKeyAndVisible];
    NSURL *url = opts[UIApplicationLaunchOptionsURLKey];
    if (url) {
        [self.root present:url];
    }
    return YES;
}
- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary<UIApplicationOpenURLOptionsKey, id> *)options {
    [self.root present:url];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
