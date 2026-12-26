obj-m += noavb_houji_ota.o
noavb_houji_ota-y := main.o blk_io.o boot_trailing.o bl_baseline.o lun4_gpt.o hooks.o
ccflags-y += -I$(src)
ifdef NOAVB_SIM_OTA
ccflags-y += -DNOAVB_ENABLE_SIM_OTA
noavb_houji_ota-y += sim_ota.o
endif
