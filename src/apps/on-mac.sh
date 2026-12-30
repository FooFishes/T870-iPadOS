#!/bin/bash
# 在 MacBook 的临时目录里编译“安装”应用，由 build-installer.sh 送来并运行。标准输出是结果（tar），其余都写到标准错误
set -euo pipefail
exec 3>&1 1>&2
app=Installer.app
mkdir "$app"
cp Installer/Info.plist "$app/Info.plist"
plutil -lint "$app/Info.plist" Installer/Installer.entitlements
xcrun --sdk iphoneos clang -arch arm64 -mios-version-min=17.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -framework UIKit -framework Foundation Installer/InstallerApp.m Installer/import_file.c Installer/macho_scan.c -o "$app/Installer"
# 临时签名，带授权。CDHash 由签名写入，制作启动镜像时放进信任列表（见 ipa.py module）
codesign -f -s - --entitlements Installer/Installer.entitlements "$app/Installer"
codesign -d -v "$app/Installer"
tar -cf - "$app" >&3
