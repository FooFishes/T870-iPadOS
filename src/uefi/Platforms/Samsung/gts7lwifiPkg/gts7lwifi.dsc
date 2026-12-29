##
#  Galaxy Tab S7 Wi-Fi (SM-T870, gts7lwifi)
#
#  只使用开源模块。屏幕沿用 ABL 点亮的 framebuffer，内核来自 boot 镜像里的 ramdisk。
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##
[Defines]
  PLATFORM_NAME             = gts7lwifi
  PLATFORM_GUID             = 5F3E1B6A-0C3D-4F8E-9E0B-7C1D2A4B8700
  PLATFORM_VERSION          = 0.1
  DSC_SPECIFICATION         = 0x00010005
  OUTPUT_DIRECTORY          = Build/gts7lwifiPkg
  SUPPORTED_ARCHITECTURES   = AARCH64
  BUILD_TARGETS             = RELEASE|DEBUG
  SKUID_IDENTIFIER          = DEFAULT
  FLASH_DEFINITION          = gts7lwifiPkg/gts7lwifi.fdf
  USE_CUSTOM_DISPLAY_DRIVER = 0
  ENABLE_SECUREBOOT         = 0
  # SM8250-AB，骁龙 865+
  SOC_TYPE                  = 1
  # 1：在 QEMU virt 上测试，只有 GIC 的地址不同
  QEMU_TEST                 = 0

!include KonaPkg/KonaPkg.dsc.inc

[PcdsFixedAtBuild]
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x9FF90000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Samsung"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Galaxy Tab S7 Wi-Fi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"SM-T870"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"gts7lwifi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"SM-T870"

  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1600
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2560
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDeviceModel|"SM-T870"

  # 全零表示不检查驱动健康状态；这项检查需要设置界面，而我们没有带
  gEfiMdeModulePkgTokenSpaceGuid.PcdDriverHealthConfigureForm|{ 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0, 0x0 }

!if $(QEMU_TEST) == 1
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x08000000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x080A0000

[BuildOptions]
  *_*_AARCH64_CC_FLAGS = -D QEMU_TEST
!endif

[LibraryClasses]
  MemoryMapLib|gts7lwifiPkg/Library/MemoryMapLib/MemoryMapLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf

  # 上游的这几份实现依赖高通的 UEFI 驱动
  PlatformSecLib|gts7lwifiPkg/Library/PlatformSecLib/PlatformSecLib.inf
  PlatformPeiLib|gts7lwifiPkg/Library/PlatformPeiLib/PlatformPeiLib.inf
  DeviceBootManagerLib|SiliciumNullPkg/Library/PlatformBootManagerLibNull/PlatformBootManagerLibNull.inf
  RamManagerLib|SiliciumNullPkg/Library/RamManagerLibNull/RamManagerLibNull.inf
  ErrataPatchesLib|SiliciumNullPkg/Library/ErrataPatchesLibNull/ErrataPatchesLibNull.inf
  SmBiosTableLib|SiliciumNullPkg/Library/SmBiosTableLibNull/SmBiosTableLibNull.inf
  AcpiTableUpdateLib|SiliciumNullPkg/Library/AcpiTableUpdateLibNull/AcpiTableUpdateLibNull.inf

!if $(TARGET) == DEBUG
  SerialPortLib|gts7lwifiPkg/Library/CrashLogSerialPortLib/CrashLogSerialPortLib.inf
!endif

[Components]
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
