[PcdsFixedAtBuild.common]
  # Point PeilessSec at DXE Heap (0xC20C0000..0xD4E00000, 301 MiB) so stack &
  # UEFI memory sit cleanly inside mapped RAM with zero overlap on Kernel/FD.
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0xC20C0000
  gArmTokenSpaceGuid.PcdSystemMemorySize|0x12D40000
  gArmPlatformTokenSpaceGuid.PcdSystemMemoryUefiRegionSize|0x04000000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x00040000
  gHoujiPkgTokenSpaceGuid.PcdUartSerialBase|0x0089C000      # SM8650 GENI console UART

  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|29
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|30
  gArmPlatformTokenSpaceGuid.PcdCoreCount|8
  gArmPlatformTokenSpaceGuid.PcdClusterCount|2

  gEmbeddedTokenSpaceGuid.PcdPrePiCpuIoSize|44
  gEmbeddedTokenSpaceGuid.PcdInterruptBaseAddress|0x09bc0000

  # SM8650 GICv3 memory map (matches TE config / stock layout)
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x17100000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x17180000
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0x17140000

[PcdsDynamicDefault.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|1200
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|2670
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|1200
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|2670
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutColumn|150   # 1200 / 8
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutRow|140     # 2670 / 19
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|150        # 1200 / 8
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|140           # 2670 / 19
