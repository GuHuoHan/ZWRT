#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# nnp_tun_diag.sh — End-to-End HAL + Coord NNP-TUN Diagnostics & Safeguard Audit

set -u

DBG_STATUS="/sys/kernel/debug/nnp/status"
NNP_DEV="/dev/nnp"
FAIL=0

pass() { printf '[PASS] %s\n' "$1"; }
warn() { printf '[WARN] %s\n' "$1"; }
fail() { printf '[FAIL] %s\n' "$1"; FAIL=1; }

printf '=== NNP-TUN HAL+Coord Diagnostic Audit ===\n'

if [ -c "$NNP_DEV" ]; then
	pass "control char device present: $NNP_DEV"
else
	fail "missing control char device: $NNP_DEV"
fi

if command -v nnp-ctl >/dev/null 2>&1; then
	TUN_STAT="$(nnp-ctl tun status 2>&1)"
	if [ $? -eq 0 ]; then
		pass "nnp-ctl tun status: $TUN_STAT"
	else
		fail "nnp-ctl tun status failed: $TUN_STAT"
	fi
else
	fail "nnp-ctl binary not found in PATH"
fi

if [ -r "$DBG_STATUS" ]; then
	TUN_LINE="$(grep '^tun_v2:' "$DBG_STATUS" 2>/dev/null || true)"
	FEAT_LINE="$(grep 'tun-fakeip' "$DBG_STATUS" 2>/dev/null || true)"
	if [ -n "$TUN_LINE" ]; then
		pass "debugfs $TUN_LINE"
	else
		fail "debugfs missing tun_v2 summary line in $DBG_STATUS"
	fi
	if [ -n "$FEAT_LINE" ]; then
		pass "hardware feat: $FEAT_LINE"
	else
		warn "debugfs tun-fakeip feature line not found"
	fi

	# Cross-check Coord active flag vs HW SDT0 tun-fakeip port enable
	case "$TUN_LINE" in
	*"active=0"*)
		case "$FEAT_LINE" in
		*"port1_en=1"*|*"port5_en=1"*|*"port6_en=1"*)
			fail "state skew: tun_v2 active=0 but HW SDT0 tun-fakeip still enabled"
			;;
		*)
			pass "inactive state consistent (HW SDT0 tun-fakeip disarmed)"
			;;
		esac
		;;
	*"active=1"*)
		pass "active state reported by nnp_coord_tun"
		;;
	esac
else
	warn "debugfs not readable: $DBG_STATUS"
fi

# Verify netdev FG-139 / N-16 safeguards on primary wired interface if ethtool exists
if command -v ethtool >/dev/null 2>&1; then
	for dev in eth0 lan1; do
		if [ -d "/sys/class/net/$dev" ]; then
			TX_CSUM="$(ethtool -k "$dev" 2>/dev/null | awk '/tx-checksumming:/ {print $2}')"
			if [ "$TX_CSUM" = "off" ]; then
				pass "$dev tx-checksumming=off (FG-139 intact)"
			elif [ -n "$TX_CSUM" ]; then
				fail "$dev tx-checksumming=$TX_CSUM (violates FG-139)"
			fi
			break
		fi
	done
fi

exit "$FAIL"
