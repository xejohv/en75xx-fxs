# SPDX-License-Identifier: GPL-2.0-only
#
# en75xx-fxs: FXS/POTS glue for Airoha AN7581 (H3C HM2004-DU)
#
# Two packages:
#   kmod-en75xx-fxs      kernel side: /dev/en75xx-fxs0 + AFE PCM + PEF31001
#   en75xx-fxs-h248      userspace: H.248/MEGACO gateway daemon (ported from
#                        rtl9617c-fxs-h248, same ABI, device path changed)

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=en75xx-fxs
PKG_VERSION:=0.1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/en75xx-fxs
  SUBMENU:=Sound Support
  TITLE:=Airoha AN7581 FXS/POTS glue (PEF31001 over SPI + AFE PCM)
  DEPENDS:=@TARGET_airoha_an7581||@TARGET_airoha
  FILES:=$(PKG_BUILD_DIR)/en75xx-fxs.ko
  KCONFIG:=
endef

define KernelPackage/en75xx-fxs/description
  Missing bottom layer for the HM2004-DU RJ11 port: AFE slot programming,
  PEF31001 DuSLIC-XS control over SPI, and /dev/en75xx-fxs0 with the
  rtl9617c-fxs /dev/fxs0 ioctl ABI (GET_HOOK/SET_STATE/SET_RING/SET_TONE/
  SET_LOOPBACK/SET_AC_PROFILE + 8 kHz S16_LE full-duplex PCM).

  Loads safely in "M0" mode (afe_enable=0): the device node appears, the AFE
  window at 0x1fbd0000 is never touched, and no SLIC probe is attempted.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./kmod/* $(PKG_BUILD_DIR)/
endef

MAKE_FLAGS += \
	KERNEL_DIR=$(LINUX_DIR) \
	KERNELRELEASE=$(LINUX_VERSION)-$(LINUX_RELEASE) \
	ARCH=$(LINUX_KARCH) \
	CROSS_COMPILE=$(TARGET_CROSS)

define Build/Compile
	+$(MAKE_VARS) $(MAKE) -C $(LINUX_DIR) \
		$(PKG_JOBS) \
		M=$(PKG_BUILD_DIR) \
		ARCH=$(LINUX_KARCH) \
		CROSS_COMPILE=$(TARGET_CROSS) \
		modules
endef

define Package/en75xx-fxs-h248
  SECTION:=net
  CATEGORY:=Network
  TITLE:=H.248/MEGACO voice gateway for en75xx-fxs0
  DEPENDS:=+kmod-en75xx-fxs
endef

define Package/en75xx-fxs-h248/description
  Pure C11 H.248.1 / MEGACO (RFC 3525) media gateway daemon for the AN7581
  FXS port (/dev/en75xx-fxs0).  Ported from rtl9617c-fxs-h248: identical ioctl
  ABI and PCM framing, only the device path and UCI namespace changed.
endef

define Package/en75xx-fxs-h248/conffiles
/etc/config/en75xx_fxs_h248
endef

define Build/Compile/en75xx-fxs-h248
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) \
		-std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -pthread \
		./h248/src/fxs-h248d.c \
		./h248/src/megaco.c \
		./h248/src/dtmf.c \
		./h248/src/g711.c \
		-lm -o $(PKG_BUILD_DIR)/fxs-h248d
endef

define Package/en75xx-fxs-h248/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/fxs-h248d $(1)/usr/bin/fxs-h248d

	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./h248/files/etc/config/en75xx_fxs_h248 $(1)/etc/config/

	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./h248/files/etc/init.d/en75xx-fxs-h248 $(1)/etc/init.d/

	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_DATA) ./h248/files/etc/hotplug.d/iface/90-en75xx-fxs-h248 $(1)/etc/hotplug.d/iface/

	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./h248/files/lib/upgrade/keep.d/en75xx-fxs-h248 $(1)/lib/upgrade/keep.d/
endef

$(eval $(call KernelPackage,en75xx-fxs))
$(eval $(call BuildPackage,en75xx-fxs-h248))
