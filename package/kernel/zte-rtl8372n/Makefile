# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZX279133 RTL8372N DSA Switch & XMAC0 LAN Conduit (`kmod-zte-rtl8372n`)
# Opt-in board package (SR1010 / SR1010-Max / SR7420); binds cleanly through
# nnp.ko exported `nnp_get_lan_service()` with zero dependency on `patches-7.3/`.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-rtl8372n
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-rtl8372n
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 RTL8372N DSA switch and XMAC0 LAN conduit
  DEPENDS:=@TARGET_zte +kmod-nnp +kmod-dsa
  FILES:= \
	$(PKG_BUILD_DIR)/zx279133-lan-conduit.ko \
	$(PKG_BUILD_DIR)/zx279133-rtl8372n.ko
  AUTOLOAD:=$(call AutoLoad,35,zx279133-lan-conduit zx279133-rtl8372n,1)
endef

define KernelPackage/zte-rtl8372n/description
  Out-of-tree RTL8372N DSA switch and XMAC0 10G USXGMII LAN conduit modules
  for ZTE ZX279133 router boards (SR1010, SR1010-Max, SR7420), binding to
  unified `nnp.ko` via `nnp_get_lan_service()`.
endef

include $(INCLUDE_DIR)/kernel-defaults.mk

PKG_FILE_DEPENDS:=$(CURDIR)/src

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	if [ ! -f "$(STAGING_DIR)/usr/include/zte/zx279133-lan.h" ] && \
	   [ -f "$(TOPDIR)/package/kernel/nnp/src/zx279133-lan.h" ]; then \
		mkdir -p $(PKG_BUILD_DIR)/include/zte; \
		$(CP) $(TOPDIR)/package/kernel/nnp/src/zx279133-lan.h \
			$(TOPDIR)/package/kernel/nnp/src/zx279133-stats.h \
			$(PKG_BUILD_DIR)/include/zte/; \
	fi
endef

define Build/Compile
	$(KERNEL_MAKE) \
		M="$(PKG_BUILD_DIR)" \
		ZTE_NPU_INC="$(STAGING_DIR)/usr/include" \
		$(if $(wildcard $(PKG_SYMVERS_DIR)/nnp.symvers),,$(if $(wildcard $(STAGING_DIR)/usr/share/nnp/Module.symvers),KBUILD_EXTRA_SYMBOLS="$(wildcard $(PKG_SYMVERS_DIR)/*.symvers) $(STAGING_DIR)/usr/share/nnp/Module.symvers")) \
		modules
endef

$(eval $(call KernelPackage,zte-rtl8372n))
