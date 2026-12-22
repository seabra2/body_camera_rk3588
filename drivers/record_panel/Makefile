# 内核编译系统会再次读取本文件，此时 KERNELRELEASE 已定义
ifneq ($(KERNELRELEASE),)

obj-m := record_panel.o
ccflags-y := -Werror

else

# 默认在板子上编译。交叉编译时用 KDIR 指定内核目录，用 CROSS_COMPILE 指定工具链前缀
KDIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= arm64

.PHONY: modules clean

modules clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) $@

endif
