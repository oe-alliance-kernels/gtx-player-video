obj-m := gtx_player_video.o
ccflags-y += -I$(KERNEL_SRC)/common_drivers/include -I$(KERNEL_SRC)/common_drivers/include/uapi
ccflags-y += -I$(MEDIA_SRC)/drivers/frame_provider/decoder/utils -I$(MEDIA_SRC)/drivers/stream_input/amports
ccflags-y += -I$(MEDIA_SRC)/drivers/common/media_clock/switch -I$(MEDIA_SRC)/drivers/common

all:
	$(MAKE) -C $(KERNEL_SRC) M=$(CURDIR) KBUILD_EXTRA_SYMBOLS="$(GTX_MEDIA_SYMBOLS)" modules

modules_install:
	$(MAKE) -C $(KERNEL_SRC) M=$(CURDIR) modules_install

clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(CURDIR) clean
