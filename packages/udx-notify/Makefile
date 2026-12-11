SCAN_DEPS := ../source.mk
SY108_RECIPE_DIR := $(dir $(realpath $(lastword $(MAKEFILE_LIST))))
include $(TOPDIR)/rules.mk
PKG_NAME:=udx-notify
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
SY108_SOURCE_PATHS := packages/udx-notify
include $(SY108_RECIPE_DIR)../source.mk
include $(INCLUDE_DIR)/package.mk

Build/Prepare = $(call SY108/Prepare,$(PKG_BUILD_DIR))

define Package/udx-notify
  SECTION:=net
  CATEGORY:=Network
  TITLE:=SY108 notification center and automation scheduler
  DEPENDS:=+udx-cellular +ubus +uci +libjson-c +libopenssl +libuci +libubus +libubox +libblobmsg-json +curl
endef

define Package/udx-notify/conffiles
/etc/config/udx-notify
/etc/udx-notify/
endef

define Build/Compile
	CC="$(TARGET_CC)" CFLAGS="$(TARGET_CFLAGS)" \
	 CPPFLAGS="$(TARGET_CPPFLAGS)" LDFLAGS="$(TARGET_LDFLAGS)" \
	 JSON_INCLUDE="$(STAGING_DIR)/usr/include" \
	 sh $(PKG_BUILD_DIR)/packages/udx-notify/build-native.sh $(PKG_BUILD_DIR)/bin -ljson-c
endef

define Package/udx-notify/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config $(1)/etc/uci-defaults
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/bin/udx-notifyd $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/packages/udx-notify/files/etc/init.d/udx-notify $(1)/etc/init.d/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/packages/udx-notify/files/etc/config/udx-notify $(1)/etc/config/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/packages/udx-notify/files/etc/uci-defaults/90-udx-notify $(1)/etc/uci-defaults/
endef
$(eval $(call BuildPackage,udx-notify))
