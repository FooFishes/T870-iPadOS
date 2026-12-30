# 安装第三方应用（.ipa）

目标：让使用者把未加密的 .ipa（开源或自己编译的应用）装进这台平板并从主屏幕打开。
受 FairPlay 加密的应用（主二进制、框架或扩展里有 `LC_ENCRYPTION_INFO_64` 且 cryptid=1）一律拒绝，
不解密、不碰 App Store、不登录账号。

## 两件事：让它“能运行”和“能安装”

### 能运行（代码签名 / 信任）

本端口自带内核和启动信任列表。内核对程序按 **CDHash** 认可：CDHash 在信任列表里，AMFI 就放行，
按普通（非平台）应用对待——沙盒容器、无平台特权，等同一个 App Store 应用。

- 采用的办法：把应用的 CDHash 作为一个**工程(engineering)信任列表模块**，在**启动时**（内核把信任列表
  内存锁成只读之前）装入。这正是 Metal 插件已经在用、真机验证过的机制。
- 生成：`src/system/ipa.py`（见下）从 .ipa 读出每个 Mach-O 的 CDHash（算法与 `src/metal/trust.py` 一致），
  产出一份第 2 版信任列表模块。`src/uefi/build.sh` 的 `pack()` 在存在 `OUT_DIR/apps.trustcache` 时，
  把它作为 `--owner-trust-cache` 的又一个模块加进启动镜像。
- 安全代价：只认可使用者放进来的这些 CDHash，不是关掉整机的代码签名。授权被 `ipa.py` 限定在普通应用
  范围内（含 `com.apple.private.*`、`platform-application` 等一律拒绝）。代价是：**新应用的 CDHash 必须
  在构建启动镜像时就知道**；设备上临时新增无法在运行时加入——内核锁定后信任列表只读，运行时 `loadModule`
  会写只读内存而 panic（已在 QEMU 复现，见 KNOWN_ISSUES 草稿 / 本分支报告）。

### 能安装（容器、登记到主屏幕）

首选让系统的 `installd` / `LSApplicationWorkspace` 完成安装：它建容器、登记到 LaunchServices、
处理扩展、更新、长按删除。社区有现成做法（AppSync）：给 `installd`/`amfid` 装一个用户态挂钩，
让它接受临时签名的用户应用，再用 `ldid` 式临时签名，交原生安装器登记。参考（**仅参考，GPL，不同机型/系统，
不照抄**）：`~/unixnu/UniXNU/scripts/appsync`（面向 sheng iPadOS 27 / arm64e）。

本分支先把**计算机侧的回退路径**打通（见下 `make-data.py --ipa`）：构建时把 .ipa 放进数据卷、把 CDHash
放进启动信任表。设备上“点一下就装”的完整链路（上面的 installd 挂钩 + 这个“安装”应用）是后续工作。

## 文件

- `src/system/ipa.py` —— 核心。`inspect`/`stage`/`module`/`selftest`。解包 .ipa、拒绝 cryptid=1、
  算 CDHash、检查授权、产出信任列表模块和容器。纯标准库，`selftest` 13 项全过，且在真实链接产物
  （Metal 插件）上与 `trust.py` 得到同一 CDHash。
- `src/system/make-data.py --ipa 应用.ipa …` —— 回退路径（计算机侧）。校验后把应用包放进数据卷的
  `containers/Bundle/Application/<UUID>/`，原始 .ipa 放进 `mobile/Media/Install/`，并在输出目录生成
  `apps.trustcache`（交给 `build.sh`）。
- `src/uefi/build.sh` —— `pack()` 多了一段：存在 `OUT_DIR/apps.trustcache` 时并入启动信任列表。
- `Installer/` —— “安装”应用（UIKit，声明 `com.apple.itunes.ipa` 文档类型），端口蓝色外观，显示
  文件名/应用名/版本/大小/“加密：无法安装”/进度，并分开显示“导入”“安装”“能否启动”三项。**由 MacBook 用 iPhoneOS SDK 编译**（`build-installer.sh`），
  此处（WSL 的 cctools）没有该 SDK，不能编译验证。
  - `macho_scan.c/.h` —— 设备上的校验核心（纯 C）：arm64 + 有签名 + 非 cryptid=1。主机测试
    `tests/macho_scan_test.c` 6 项全过（gcc `-fsanitize=address,undefined -Werror`）。
  - `import_file.c/.h` —— 把 .ipa 复制进 `/var/mobile/Media/Install`（纯 C）：先写临时文件，核对后再改名，
    所以失败、空间不足或取消时原来的同名文件不变。改名前的一刻是提交点：之前都能取消；之后显示“已经导入”，
    取消只会不再安装。安装功能本身还没有写。主机测试 `tests/import_file_test.c`。
  - `InstallerApp.m` —— 界面与文档接收；复制在后台进行，可以取消。安装动作委托给后端
    `Gts7lInstallIPA`（待实现，见上）；没有后端时如实显示“这个版本还没有安装功能”。
  - `Info.plist` / `Installer.entitlements` —— 文档类型与受限授权（语法已校验）。
- `build-installer.sh` —— 把源码和 `on-mac.sh` 送到 MacBook 的临时目录里编译，用完删除并核对。`on-mac.sh` 是在那里运行的编译步骤，
  警告当作错误。已经编译通过，还没有在平板上运行过。

## 在 QEMU 里测

- `ipa.py selftest` 与 `tests/run.sh`（在 WSL 里运行）：主机即可跑，不需设备。
- 启动信任模块：把 `ipa.py module` 产出的模块放到固件 `OUT_DIR/apps.trustcache`，
  `build.sh` 会并入启动镜像，内核日志出现 “loaded external trust cache module: 3”。
- 完整“装上并出现在主屏幕”：需要 MacBook 构建的数据卷（`make-data.sh`）+ 设备上的安装器/挂钩，
  本分支尚未验证（见报告的待办步骤）。
