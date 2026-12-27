obj-m += noavb_partition_redirect.o
noavb_partition_redirect-y := main.o blk_io.o boot_trailing.o bl_baseline.o lun4_gpt.o hooks.o
ccflags-y += -I$(src)
ifdef NOAVB_SIM_OTA
ccflags-y += -DNOAVB_ENABLE_SIM_OTA
noavb_partition_redirect-y += sim_ota.o
endif
