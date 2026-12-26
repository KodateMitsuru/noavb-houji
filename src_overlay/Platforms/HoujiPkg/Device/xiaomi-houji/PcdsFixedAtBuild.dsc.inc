[PcdsFixedAtBuild.common]
  gArmTokenSpaceGuid.PcdSystemMemorySize|0x400000000        # 16GB (houji)
  gAndromedaPkgTokenSpaceGuid.PcdUartSerialBase|0x0089C000  # SM8650 GENI console UART

  # Match PlatformMemoryMapLib ("CPU Vectors" 0xA7600000, "UEFI Stack" 0xA760D000)
  # instead of SM8850's 0xC6E00000/0xC6E0D000 which fall inside houji's DXE Heap (WRITE_BACK_XN).
  gAndromedaPkgTokenSpaceGuid.PcdCpuVectorBaseAddress|0xA7600000
  gEmbeddedTokenSpaceGuid.PcdPrePiStackBase|0xA760D000

  # QEMU sm8650 GICv3 memory map (matches TE config / stock layout)
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x17100000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x17180000
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0x17140000

  # Xiaomi 14 (houji) 1200x2670 DSI Display
  gAndromedaPkgTokenSpaceGuid.PcdMipiFrameBufferWidth|1200
  gAndromedaPkgTokenSpaceGuid.PcdMipiFrameBufferHeight|2670

  # SMBIOS Info (Xiaomi 14 / houji / 23127PN0CC)
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemBrand|"Xiaomi"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"23127PN0CC"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"Xiaomi 14 (houji)"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosSystemModel|"23127PN0CC"
  gAndromedaPkgTokenSpaceGuid.PcdSmbiosBoardModel|"houji"

  gAndromedaPkgTokenSpaceGuid.PcdABLProduct|"houji"

[PcdsDynamicDefault.common]
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|1200
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|2670
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|1200
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|2670
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutColumn|150   # 1200 / 8
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutRow|140     # 2670 / 19
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|150        # 1200 / 8
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|140           # 2670 / 19
