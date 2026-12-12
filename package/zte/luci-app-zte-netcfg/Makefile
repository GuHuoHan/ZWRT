# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI Support for ZTE Network Settings (WAN Dial-up / Router Bridge / Switch DHCP)
LUCI_DEPENDS:=+luci-base
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-netcfg
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

# The network-facing backend is zte-netcfg-ctl, shipped by this package.
#
# It edits br-lan ports, which is exactly what zte-iptv-ctl does for the IPTV
# channel. Two independent writers of the same bridge is what broke the
# original PON features before, so:
#
#   * Both scripts share the same lock directory, so they can never rewrite
#     br-lan concurrently.
#   * The pulled-port ledger of this feature lives in its own namespace
#     (zte_netcfg.main._pulled_ports), so disabling one feature never
#     restores ports owned by the other.
#   * Port ownership ends up mutually exclusive without extra bookkeeping: a
#     port that IPTV pulled is no longer a member of br-lan, so neither script
#     offers it to the other.
#
# The package therefore stays independent of luci-app-zte-iptv on purpose.

define Package/luci-app-zte-netcfg/prerm
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ] && [ "$${PKG_UPGRADE}" != "1" ]; then
	if [ -x /usr/sbin/zte-netcfg-ctl ]; then
		/usr/sbin/zte-netcfg-ctl disable >/dev/null 2>&1 || true
	fi
fi
exit 0
endef

# NOTE: no custom Package/.../install here. luci.mk defines its own install
# (root/ is copied with cp -pR, which preserves file modes), and any custom
# definition placed before `include luci.mk` is silently overridden. Keep
# zte-netcfg-ctl executable in the source tree so it lands 0755 in the image.

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
