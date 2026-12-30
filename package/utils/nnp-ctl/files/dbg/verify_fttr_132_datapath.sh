#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# verify_fttr_132_datapath.sh — On-board ZX279132 Dual-XMAC FTTR Datapath Audit

set -eu

DBG_DIR="${NNP_DBG_DIR:-/sys/kernel/debug/nnp}"
NPPT_SYS="/sys/bus/platform/devices/19000000.ethernet"

fail() {
	echo "[FAIL] $*" >&2
	exit 1
}

[ -d "$DBG_DIR" ] || fail "missing debugfs $DBG_DIR"
[ -f "$DBG_DIR/fttr_fdb" ] || fail "missing $DBG_DIR/fttr_fdb"

FDB_HDR="$(head -n 1 "$DBG_DIR/fttr_fdb")"
echo "[INFO] fttr_fdb: $FDB_HDR"

echo "$FDB_HDR" | grep -q "comp_port=1" || fail "companion_port not active"
echo "$FDB_HDR" | grep -q "own_xmac=1" || fail "132 dedicated own_xmac not active"
echo "$FDB_HDR" | grep -q "comp_xmac=0" || fail "comp_xmac must be XMAC0 (0)"
echo "$FDB_HDR" | grep -q "comp_hw_port=5" || fail "comp_hw_port must be UNI 5"

ip link show mini-olt >/dev/null 2>&1 || fail "mini-olt netdev missing"
ip link show fttr0 >/dev/null 2>&1 || fail "fttr0 netdev missing"

if [ -d "$NPPT_SYS" ]; then
	for attr in fttr_up_hw fttr_up_hw_active fttr_hairpin fttr_onu_mask; do
		[ -e "$NPPT_SYS/$attr" ] || fail "missing sysfs $NPPT_SYS/$attr"
	done
fi

if [ -e /sys/class/misc/peripheral/device/olt_type ]; then
	OLT_TYPE="$(cat /sys/class/misc/peripheral/device/olt_type)"
	[ "$OLT_TYPE" = "zx279132-fpga" ] || fail "unexpected olt_type=$OLT_TYPE"
	echo "[INFO] olt_type=$OLT_TYPE state=$(cat /sys/class/misc/peripheral/device/fpga_state 2>/dev/null || echo unknown)"
fi

echo "[PASS] ZX279132 Dual-XMAC FTTR datapath audit passed"
