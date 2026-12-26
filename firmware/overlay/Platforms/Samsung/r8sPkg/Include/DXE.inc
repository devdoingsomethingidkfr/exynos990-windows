  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
  INF MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  INF MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf
  INF EmbeddedPkg/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf
  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  INF EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  INF EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf
  INF MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  INF ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  INF ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  INF SamsungPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF SamsungPkg/Drivers/GpioDxe/GpioDxe.inf
  INF SamsungPkg/Drivers/UsiDxe/UsiDxe.inf
  # r8s-woa: SPEEDY through the ACPM co-processor instead of the bus itself (ACPM owns
  # the PMIC bus on bit-24 bootloaders; SpeedyDxe's transfers never completed).
  INF r8sPkg/Drivers/R8sAcpmSpeedyDxe/R8sAcpmSpeedyDxe.inf
  INF SamsungPkg/Drivers/HsI2cDxe/HsI2cDxe.inf
  # r8s-woa: PmicDxe back, on R8sAcpmSpeedyDxe (it hung on SpeedyDxe: bit-24 bootloaders).
  INF SamsungPkg/Drivers/PmicDxe/PmicDxe.inf

  # r8s-woa: storage stack from x1s (UFS + microSD)
  INF MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf

  INF SamsungPkg/Drivers/UfsDxe/UfsDxe.inf
  INF SamsungPkg/Drivers/MshcDxe/MshcDxe.inf

  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf
  INF FatPkg/EnhancedFatDxe/Fat.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 0
  INF SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf
!endif
  INF SiliciumPkg/Drivers/KeypadDeviceDxe/KeypadDeviceDxe.inf
  INF SiliciumPkg/Drivers/KeypadDxe/KeypadDxe.inf

  # r8s-woa: USB device mode (DWC3) from x1s, used by FFU mode
  INF SamsungPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  # r8s-woa: DWC3 left in host (xHCI) mode for Windows at ExitBootServices
  INF r8sPkg/Drivers/UsbHostDxe/UsbHostDxe.inf
  # r8s-woa: secondary cores for Windows via the ACPI parking protocol
  INF r8sPkg/Drivers/R8sParkDxe/R8sParkDxe.inf

  INF SamsungPkg/Drivers/RngDxe/RngDxe.inf

  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf
