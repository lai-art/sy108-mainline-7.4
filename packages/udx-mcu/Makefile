SCAN_DEPS := ../source.mk
SY108_RECIPE_DIR := $(dir $(realpath $(lastword $(MAKEFILE_LIST))))
include $(TOPDIR)/rules.mk
PKG_NAME:=udx-mcu
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
SY108_SOURCE_PATHS := packages/udx-mcu
include $(SY108_RECIPE_DIR)../source.mk
include $(INCLUDE_DIR)/package.mk

Build/Prepare = $(call SY108/Prepare,$(PKG_BUILD_DIR))

define Package/udx-mcu
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=SY108 MCU control, flash backup and LDROM IAP tool
endef

define Package/udx-mcu/description
  Userspace control, flash backup and LDROM IAP update tool for the
  SY108 board MCU (CS32G020). Talks to /dev/sy108_mcu provided by the
  in-tree sy108-mcu driver.
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -std=gnu11 -Wall -Wextra \
	 -I$(PKG_BUILD_DIR)/packages/udx-mcu/src \
	 $(PKG_BUILD_DIR)/packages/udx-mcu/src/udx710-mcu.c $(TARGET_LDFLAGS) \
	 -o $(PKG_BUILD_DIR)/udx710-mcu
endef

define Package/udx-mcu/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/udx710-mcu $(1)/usr/sbin/
endef

$(eval $(call BuildPackage,udx-mcu))
