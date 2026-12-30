#!/usr/bin/env python3
"""生成 iPadOS 数据卷（/private/var）的内容，并在格式化之后补上所有者。由 make-data.sh 调用。

  make-data.py pack 系统盘镜像 输出.tar [插件]  从系统卷取出 /private/var，加上首次启动需要的目录和设置；
                                              给出的 Metal 插件（src/metal）存在时一起放入
  make-data.py finish 输出.tar 数据卷镜像     写入所有者、权限和固定的卷 UUID，再逐项核对内容

macOS 上改所有者需要管理员密码，所以由这里直接修改镜像里的 inode。
"""
import io
import plistlib
import stat
import subprocess
import sys
import tarfile
import tempfile
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True
import apfs  # noqa: E402

VOLUME_UUID = uuid.UUID('7E870DA7-A000-4B1D-9C35-54375769F150')   # 与内核补丁 data-volume.patch 一致
SYSTEM_AT = 256                                                 # make-disk.py 里 ipados-os 的起始块
SKIP = ('./staged_system_apps/',)                               # 预装应用，467 MB，首次启动不需要
ROOT, MOBILE, INSTALLD = (0, 0), (501, 501), (33, 33)

DIRECTORIES = [
    ('./keybags', ROOT, 0o700), ('./mobile/tmp', MOBILE, 0o700), ('./containers', ROOT, 0o755),
    ('./containers/Bundle', INSTALLD, 0o755), ('./containers/Data', INSTALLD, 0o755),
    ('./containers/Data/System', INSTALLD, 0o755), ('./containers/Shared', INSTALLD, 0o755),
    ('./containers/Shared/SystemGroup', INSTALLD, 0o755), ('./containers/Temp', INSTALLD, 0o755),
    ('./db/dhcpclient', ROOT, 0o755), ('./db/dhcpclient/leases', ROOT, 0o755),    # 地址租约。configd 启动时数据卷还没有挂载，它自己建不了
]
BUILD = '21H461'
# 没有压缩格式的帧缓冲，也还没有 GPU
DISPLAY = {'CAEnableDeepFramebuffer': False, 'CAEnableFramebufferCompression': False, 'CAEnableIOSurfaceCompression': False}
SETTINGS = {
    # 跳过设置助理
    'mobile/Library/Preferences/com.apple.purplebuddy': {
        'SetupDone': True, 'SetupFinishedAllSteps': True, 'SetupVersion': 11, 'daemonizeNeedsToRun': False},
    # 主屏幕：不自动调暗和锁屏（还没有按键和触摸，熄屏后回不来），程序启动慢时不结束它
    'mobile/Library/Preferences/com.apple.springboard': {
        'SBDisableAutoDim': True, 'SBDontDimOrLockOnAC': True, 'SBDisableIdleSleep': True,
        'BKNoWatchdogs': True, 'MCForceShowCloudConfigurationUI': False},
    'mobile/Library/Preferences/com.apple.managedconfiguration.notbackedup': {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False},
    # 没有升级过，不需要迁移数据
    'mobile/Library/Preferences/com.apple.migration': {
        'LastSystemVersion': BUILD, 'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': BUILD}},
    **{f'{home}/Library/Preferences/{name}': DISPLAY for home in ('root', 'mobile') for name in ('backboardd', '.GlobalPreferences')},
}

# 停用两个依赖苹果硬件的服务。这是 launchd 自己的停用列表：系统服务和 mobile 用户的服务各一份；migrated 表示不再从旧格式导入
# watchdogd        没有硬件看门狗（IOWatchdog）时反复崩溃，launchd 随后让系统 panic
# fairplayd.A2     一启动就退出，发给它的请求留在 launchd 里，永远没有答复。定位服务因此停住，地图、新闻等应用打开后是黑屏。
#                  停用后请求立刻得到“没有这个服务”。受 FairPlay 保护的内容本来就不能播放
OFF = plistlib.dumps({'com.apple.watchdogd': True, 'com.apple.fairplayd.A2': True})
OVERRIDES = {
    'db/com.apple.xpc.launchd/disabled.plist': OFF,
    'db/com.apple.xpc.launchd/disabled.501.plist': OFF,
    'db/com.apple.xpc.launchd/disabled.migrated': b'',
}


# 内核把这个目录叠加到 /System/Library/Extensions，见 src/device/patches/xnu/data-volume.patch
ADDONS = './ngpu/addons'
PROGRAMS = ('NativeAdrenoMetal', 'libvulkan_freedreno.dylib')


def plugin_items(bundle):
    """Metal 插件和旁边的标记文件。有标记时插件才向系统提供 GPU，没有时它只做一次自检。"""
    def entry(name, mode, data=None):
        item = tarfile.TarInfo(name)
        item.type, item.mode = (tarfile.DIRTYPE if data is None else tarfile.REGTYPE), mode
        item.size = len(data or b'')
        return name, (item, data or b'')
    yield entry('./ngpu', 0o755)
    yield entry(ADDONS, 0o755)
    yield entry(f'{ADDONS}/NativeAdrenoMetal.publish', 0o644, b'1\n')
    for path in [bundle, *sorted(bundle.rglob('*'))]:
        name = f'{ADDONS}/{path.relative_to(bundle.parent).as_posix()}'
        if path.is_symlink():
            sys.exit(f'{path} 是符号链接')
        yield entry(name, 0o755) if path.is_dir() else entry(name, 0o755 if path.name in PROGRAMS else 0o644, path.read_bytes())


def pack(image, output, plugin=None):
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / 'var.tar'
        subprocess.run([sys.executable, HERE / 'apfs.py', '--at', str(SYSTEM_AT), image, '/private/var', source],
                       check=True, stdout=subprocess.DEVNULL)
        items = {}
        with tarfile.open(source) as tar:
            for item in tar:
                if not item.name.startswith(SKIP):
                    items[item.name] = (item, tar.extractfile(item).read() if item.isreg() else b'')
    for name, (uid, gid), mode in DIRECTORIES:
        if name not in items:
            item = tarfile.TarInfo(name)
            item.type, item.uid, item.gid, item.mode = tarfile.DIRTYPE, uid, gid, mode
            items[name] = (item, b'')
    for path, values in SETTINGS.items():
        name = f'./{path}.plist'
        content = plistlib.loads(items[name][1]) if name in items else {}
        content.update(values)
        data = plistlib.dumps(content, fmt=plistlib.FMT_BINARY)
        item = tarfile.TarInfo(name)
        item.uid, item.gid = MOBILE if path.startswith('mobile/') else ROOT
        item.mode, item.size = 0o644, len(data)
        items[name] = (item, data)
    for path, data in OVERRIDES.items():
        item = tarfile.TarInfo(f'./{path}')
        item.mode, item.size = 0o644, len(data)
        items[item.name] = (item, data)
    if plugin and Path(plugin).is_dir():
        items.update(plugin_items(Path(plugin)))
        print('包含 Metal 插件')
    with tarfile.open(output, 'w', format=tarfile.PAX_FORMAT) as out:
        for name in sorted(items):
            if name != '.' and name.rsplit('/', 1)[0] not in items:
                sys.exit(f'{name} 的上级目录不存在')
            out.addfile(items[name][0], io.BytesIO(items[name][1]))
    print(f'{len(items)} 项，{sum(len(data) for _, data in items.values())} 字节')


def tree(volume):
    """路径 -> inode 编号"""
    found, pending = {'.': apfs.ROOT_DIR}, [('.', apfs.ROOT_DIR)]
    while pending:
        path, number = pending.pop()
        for name, child in volume.children(number):
            found[f'{path}/{name}'] = child
            if stat.S_ISDIR(volume.inode(child)['mode']):
                pending.append((f'{path}/{name}', child))
    return found


def finish(source, image):
    with tarfile.open(source) as tar:
        items = {item.name: (item, tar.extractfile(item).read() if item.isreg() else b'') for item in tar}
    volume = apfs.Volume(image, writable=True)
    found = tree(volume)
    missing, extra = sorted(items.keys() - found.keys()), sorted(found.keys() - items.keys())
    if missing:
        sys.exit(f'镜像里缺少 {missing[:5]}')
    print('macOS 自己加的：', extra or '没有')
    owners = {}
    for path, number in found.items():
        item = items[path][0] if path in items else None
        owners[number] = (item.uid, item.gid, item.mode) if item else (0, 0, stat.S_IMODE(volume.inode(number)['mode']))
    changed = volume.set_owners(owners)
    if changed != len(owners):
        sys.exit(f'应改 {len(owners)} 个，实际 {changed} 个')
    volume.set_uuid(VOLUME_UUID)
    volume.file.close()
    # 重新打开，逐项核对
    volume = apfs.Volume(image)
    if volume.super[240:256] != VOLUME_UUID.bytes or tree(volume) != found:
        sys.exit('写入后读回的内容不对')
    for path, (item, data) in items.items():
        info = volume.inode(found[path])
        same = (info['uid'], info['gid'], stat.S_IMODE(info['mode'])) == (item.uid, item.gid, item.mode)
        if item.isreg():
            same = same and stat.S_ISREG(info['mode']) and volume.content(info) == data
        elif item.issym():
            same = same and dict((n, v) for n, _, v in volume.xattrs(found[path]))['com.apple.fs.symlink'].split(b'\0')[0].decode() == item.linkname
        else:
            same = same and stat.S_ISDIR(info['mode'])
        if not same:
            sys.exit(f'{path} 与原件不一致')
    print(f'{len(items)} 项的内容、所有者和权限都一致，卷 UUID {str(VOLUME_UUID).upper()}')


if __name__ == '__main__':
    if sys.argv[1:2] not in (['pack'], ['finish']) or not 4 <= len(sys.argv) <= (5 if sys.argv[1] == 'pack' else 4):
        sys.exit(__doc__)
    {'pack': pack, 'finish': finish}[sys.argv[1]](*sys.argv[2:])
