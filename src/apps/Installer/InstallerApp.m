// “安装” —— 从“文件”或 Safari 点开 .ipa 后，显示信息并安装未加密的应用。
// 端口的蓝色外观。真机用 MacBook 上的 iPhone SDK 编译（见 build-installer.sh），此处不能编译验证。
//
// 已写：文档类型接收、界面（文件名/应用名/版本/大小/“加密：无法安装”/进度）、
//       校验前端（调用后端对解包后的每个 Mach-O 跑 macho_scan，拒绝 cryptid=1）。
// 待做（后端）：解包 .ipa、驱动 MobileInstallation/LSApplicationWorkspace 登记到主屏幕。
//       见 src/apps/README.md。设备上无法在运行时加信任列表（内核锁定后只读，见 PROGRESS），
//       所以后端要么走 AppSync 式的 installd/amfid 挂钩，要么应用的 CDHash 已在启动信任表里。
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include "macho_scan.h"

// 端口的蓝（与锁屏、内置应用的色调一致）
static UIColor *PortBlue(void) { return [UIColor colorWithRed:0.0 green:0.33 blue:0.80 alpha:1.0]; }

// 后端：解包 .ipa 到临时目录，对每个 Mach-O 调用 macho_scan，全部通过则交给系统安装器登记。
// 返回是否成功；失败时 error 写明原因。实现见 README（gts7l-appinst / AppSync 层）。
extern BOOL Gts7lInstallIPA(NSString *ipaPath, void (^progress)(float), NSError **error);

@interface RootVC : UIViewController
@property(nonatomic, strong) UILabel *title, *fileName, *appName, *version, *size, *verdict;
@property(nonatomic, strong) UIProgressView *progress;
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
    self.title = row([UIFont boldSystemFontOfSize:28]);
    self.title.text = @"安装应用";
    self.fileName = row([UIFont systemFontOfSize:17]);
    self.appName = row([UIFont boldSystemFontOfSize:20]);
    self.version = row([UIFont systemFontOfSize:15]);
    self.size = row([UIFont systemFontOfSize:15]);
    self.verdict = row([UIFont systemFontOfSize:16]);
    self.progress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    self.progress.progressTintColor = [UIColor whiteColor];
    [stack addArrangedSubview:self.progress];
}

- (void)present:(NSURL *)url {
    BOOL scoped = [url startAccessingSecurityScopedResource];
    NSNumber *bytes = nil;
    [url getResourceValue:&bytes forKey:NSURLFileSizeKey error:nil];
    self.fileName.text = url.lastPathComponent;
    self.appName.text = @"…";
    self.size.text = [NSString stringWithFormat:@"大小：%@",
        [NSByteCountFormatter stringFromByteCount:bytes.longLongValue countStyle:NSByteCountFormatterCountStyleFile]];
    self.verdict.text = @"正在检查…";

    // 把 .ipa 复制到固定文件夹，后端从那里安装（也便于计算机侧放入的 .ipa 共用同一路径）
    NSString *dir = @"/var/mobile/Media/Install";
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *dest = [dir stringByAppendingPathComponent:url.lastPathComponent];
    [[NSFileManager defaultManager] removeItemAtPath:dest error:nil];
    NSError *copyErr = nil;
    [[NSFileManager defaultManager] copyItemAtURL:url toURL:[NSURL fileURLWithPath:dest] error:&copyErr];
    if (scoped) {
        [url stopAccessingSecurityScopedResource];
    }
    if (copyErr) {
        self.verdict.text = [@"无法读取文件：" stringByAppendingString:copyErr.localizedDescription];
        return;
    }

    __weak RootVC *weak = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSError *err = nil;
        BOOL okToInstall = Gts7lInstallIPA(dest, ^(float p) {
            dispatch_async(dispatch_get_main_queue(), ^{ [weak.progress setProgress:p animated:YES]; });
        }, &err);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (okToInstall) {
                weak.verdict.text = @"已安装，可在主屏幕打开";
            } else if (err && [err.domain isEqualToString:@"gts7l.encrypted"]) {
                weak.verdict.text = @"加密：无法安装（受 FairPlay 保护的应用不支持）";
            } else {
                weak.verdict.text = [@"无法安装：" stringByAppendingString:err ? err.localizedDescription : @"未知原因"];
            }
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
