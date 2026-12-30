# SPDX-License-Identifier: GPL-2.0-only
# Shared Wi-Fi / WOE IRQ and mt76-tx worker CPU affinity tuning for ZTE
# ZX279133 (2-core) and ZX279132 (4-core) boards.

ZTE_WIFI_PINNED_IRQS=" "

zte_wifi_set_irq_mask() {
	local irq="$1" mask="$2"
	case "$irq" in
	''|*[!0-9]*) return 0 ;;
	esac
	[ -w "${ZTE_PROC_IRQ_ROOT:-/proc/irq}/$irq/smp_affinity" ] && \
		printf '%x' "$mask" > "${ZTE_PROC_IRQ_ROOT:-/proc/irq}/$irq/smp_affinity" 2>/dev/null
}

zte_wifi_mark_pinned_irq() {
	local irq="$1"
	case "$ZTE_WIFI_PINNED_IRQS" in
	*" $irq "*) ;;
	*) ZTE_WIFI_PINNED_IRQS="${ZTE_WIFI_PINNED_IRQS}${irq} " ;;
	esac
}

zte_wifi_is_pinned_irq() {
	case "$ZTE_WIFI_PINNED_IRQS" in
	*" $1 "*) return 0 ;;
	esac
	return 1
}

# Pin both child MSI virq and any non-hierarchical DesignWare PCIe MSI parent
# GICv3 SPI (when chip_name is DWPCI-MSI rather than 1:1 ZX279133-MSI) so MSI
# demux never bounces across CPU0 via software IPI redirect (FG-FUS-25).
zte_wifi_pin_msi_and_parent() {
	local pci_dev="$1" msi_irq="$2" mask="$3"
	local sys_irq_root="${ZTE_SYS_IRQ_ROOT:-/sys/kernel/irq}"
	local chip rc_dir spi_hex spi want_hwirq irqd pchip phwirq pirq

	zte_wifi_set_irq_mask "$msi_irq" "$mask"
	zte_wifi_mark_pinned_irq "$msi_irq"
	[ -r "$sys_irq_root/$msi_irq/chip_name" ] || return 0
	IFS= read -r chip < "$sys_irq_root/$msi_irq/chip_name" 2>/dev/null || return 0
	case "$chip" in
	ZX279133-MSI) return 0 ;;
	DWPCI-MSI|*MSI*|*msi*)
		rc_dir=$(readlink -f "$pci_dev" 2>/dev/null || echo "$pci_dev")
		while [ -n "$rc_dir" ] && [ "$rc_dir" != "/" ]; do
			if [ -r "$rc_dir/of_node/interrupts" ]; then
				spi_hex=$(hexdump -v -e '1/4 "%08x\n"' "$rc_dir/of_node/interrupts" 2>/dev/null | sed -n '2p')
				if [ -n "$spi_hex" ]; then
					spi=$((0x$spi_hex))
					want_hwirq=$((spi + 32))
					for irqd in "$sys_irq_root"/[0-9]*; do
						[ -r "$irqd/chip_name" ] && [ -r "$irqd/hwirq" ] || continue
						IFS= read -r pchip < "$irqd/chip_name" 2>/dev/null || continue
						IFS= read -r phwirq < "$irqd/hwirq" 2>/dev/null || continue
						if [ "$pchip" = "GICv3" ] && [ "$phwirq" = "$want_hwirq" ]; then
							pirq="${irqd##*/}"
							zte_wifi_set_irq_mask "$pirq" "$mask"
							zte_wifi_mark_pinned_irq "$pirq"
							break
						fi
					done
				fi
				break
			fi
			rc_dir="${rc_dir%/*}"
		done
		;;
	esac
}

zte_wifi_pin_tx_kthreads() {
	local mask="$1" hex_mask pid_dir pid comm cmd

	[ -d "${ZTE_SYS_MOD_MT76:-/sys/module/mt76}" ] || return 0
	command -v taskset >/dev/null 2>&1 || return 0
	case "$mask" in
	''|*[!0-9]*) return 0 ;;
	esac
	hex_mask=$(printf '%x' "$mask")
	for pid_dir in "${ZTE_PROC_ROOT:-/proc}"/[0-9]*; do
		[ -r "$pid_dir/comm" ] || continue
		[ ! -e "$pid_dir/exe" ] || continue
		cmd=""
		IFS= read -r cmd < "$pid_dir/cmdline" 2>/dev/null || true
		[ -z "$cmd" ] || continue
		IFS= read -r comm < "$pid_dir/comm" 2>/dev/null || continue
		case "$comm" in
		mt76-tx*)
			pid="${pid_dir##*/}"
			case "$pid" in
			''|*[!0-9]*) continue ;;
			esac
			taskset -p "$hex_mask" "$pid" >/dev/null 2>&1 || true
			;;
		esac
	done
}

zte_wifi_tune_irqs() {
	local proc_intr="${ZTE_PROC_INTERRUPTS:-/proc/interrupts}"
	local proc_cpu="${ZTE_PROC_CPUINFO:-/proc/cpuinfo}"
	local pci_root="${ZTE_PCI_DEVICES_ROOT:-/sys/bus/pci/devices}"
	local ncpu dev vendor device msi has_msi legacy_irq line irq mask
	local has_mt_hif mt_pri_mask mt_hif_mask woe0_mask woe1_mask
	local pcie1_idle_mask msi_fallback_mask tx_kthread_mask ath_mask

	ZTE_WIFI_PINNED_IRQS=" "
	[ -r "$proc_intr" ] || return 0
	ncpu=$(grep -c '^processor[[:space:]]*:' "$proc_cpu" 2>/dev/null || echo 1)
	[ "$ncpu" -ge 2 ] 2>/dev/null || return 0

	has_mt_hif=0
	grep -Eq 'mt79(15|96)e[-_]hif' "$proc_intr" 2>/dev/null && has_mt_hif=1

	if [ "$ncpu" -ge 4 ]; then
		if [ "$has_mt_hif" = "1" ]; then
			# 4-core ZX279132 2-HIF (G7615AV5 / SR7420):
			# CPU0=NPU-RX/PON, CPU1=NPU-local/USB3,
			# CPU2(0x4)=primary HIF + WOE0, CPU3(0x8)=HIF2 + WOE1 + mt76-tx.
			mt_pri_mask=4
			mt_hif_mask=8
			woe0_mask=4
			woe1_mask=8
			pcie1_idle_mask=8
			msi_fallback_mask=8
			tx_kthread_mask=8
			ath_mask=8
		else
			# 4-core ZX279132 1-HIF (G100, HIF2 downgraded/unused):
			# CPU0(0x1)=NPU-RX/PON, CPU1(0x2)=NPU-local + WOE0 + idle pcie1,
			# CPU2(0x4)=NPU-IDM + WOE1 + mt76-tx,
			# CPU3(0x8)=dedicated mt7915e/mt7996e primary MSI + pcie0 RC.
			mt_pri_mask=8
			mt_hif_mask=8
			woe0_mask=2
			woe1_mask=4
			pcie1_idle_mask=2
			msi_fallback_mask=8
			tx_kthread_mask=4
			ath_mask=8
		fi
	else
		# 2-core ZX279133: isolate all Wi-Fi/WOE/MSI/mt76-tx onto CPU1 (0x2).
		mt_pri_mask=2
		mt_hif_mask=2
		woe0_mask=2
		woe1_mask=2
		pcie1_idle_mask=2
		msi_fallback_mask=2
		tx_kthread_mask=2
		ath_mask=2
	fi

	for dev in "$pci_root"/*; do
		[ -r "$dev/vendor" ] || continue
		read -r vendor < "$dev/vendor" 2>/dev/null || continue
		device=""
		[ -r "$dev/device" ] && { read -r device < "$dev/device" 2>/dev/null || device=""; }
		case "$vendor" in
		0x17cb) mask="$ath_mask" ;;
		0x14c3)
			case "$device" in
			0x7906|0x7915|0x7990|0x7992|0x7993|0x7996)
				mask="$mt_pri_mask"
				;;
			*)
				if [ "$has_mt_hif" = "1" ]; then
					mask="$mt_hif_mask"
				else
					mask="$pcie1_idle_mask"
				fi
				;;
			esac
			;;
		*) continue ;;
		esac
		has_msi=0
		if [ -d "$dev/msi_irqs" ]; then
			for msi in "$dev"/msi_irqs/*; do
				[ -e "$msi" ] || continue
				has_msi=1
				zte_wifi_pin_msi_and_parent "$dev" "${msi##*/}" "$mask"
			done
		fi
		if [ -r "$dev/irq" ]; then
			read -r legacy_irq < "$dev/irq" 2>/dev/null || legacy_irq=""
			if [ -n "$legacy_irq" ] && [ "$legacy_irq" != "0" ] && \
			   ! zte_wifi_is_pinned_irq "$legacy_irq"; then
				zte_wifi_set_irq_mask "$legacy_irq" "$mask"
				zte_wifi_mark_pinned_irq "$legacy_irq"
			fi
		fi
	done

	while IFS= read -r line; do
		irq="${line%%:*}"
		irq="${irq#"${irq%%[![:space:]]*}"}"
		case "$irq" in
		''|*[!0-9]*) continue ;;
		esac
		case "$line" in
		*zte-nnp-woe1*)
			zte_wifi_set_irq_mask "$irq" "$woe1_mask"
			;;
		*zte-nnp-woe0*)
			zte_wifi_set_irq_mask "$irq" "$woe0_mask"
			;;
		*zte-nnp-woe-tkpla*)
			zte_wifi_set_irq_mask "$irq" "$woe1_mask"
			;;
		*zx-woe1*)
			zte_wifi_set_irq_mask "$irq" "$woe1_mask"
			;;
		*zx-woe0*|*zx-woe-tx*)
			zte_wifi_set_irq_mask "$irq" "$woe0_mask"
			;;
		*zx-woe-rx*)
			zte_wifi_set_irq_mask "$irq" "$woe1_mask"
			;;
		*mt7915e-hif*|*mt7915e_hif*|*mt7996e-hif*|*mt7996e_hif*)
			zte_wifi_set_irq_mask "$irq" "$mt_hif_mask"
			;;
		*mt7915e*|*mt7996e*)
			zte_wifi_set_irq_mask "$irq" "$mt_pri_mask"
			;;
		*ath12k*)
			zte_wifi_set_irq_mask "$irq" "$ath_mask"
			;;
		*15200000.pcie*|*[[:space:]]pcie0*)
			zte_wifi_is_pinned_irq "$irq" || \
				zte_wifi_set_irq_mask "$irq" "$mt_pri_mask"
			;;
		*15204000.pcie*|*15202000.pcie*|*[[:space:]]pcie1*)
			zte_wifi_is_pinned_irq "$irq" || \
				zte_wifi_set_irq_mask "$irq" "$pcie1_idle_mask"
			;;
		*dw-pci-msi*|*pcie-msi*)
			zte_wifi_is_pinned_irq "$irq" || \
				zte_wifi_set_irq_mask "$irq" "$msi_fallback_mask"
			;;
		esac
	done < "$proc_intr"

	zte_wifi_pin_tx_kthreads "$tx_kthread_mask"
}
