/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FPGA132_OLT_H
#define FPGA132_OLT_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/ioctl.h>

#include "zte_fttrd.h"

/*
 * ZTE ZX279132 Downstream FTTR External SRAM FPGA OLT Interface
 * (G7615 V1, G7615A, CMDC/ZTE HX5-FM1Pro, G100)
 *
 * Completely independent of ZX279201 (zx201_olt.c):
 *  - Uses OEM 16-byte /dev/peripheral struct fpga132_kreq ABI:
 *      * 0x35 (READ):  7-byte full-duplex frame {hi7, lo8, 0x00, rx[0..3]}
 *      * 0x36 (WRITE): 7-byte frame {0x80|hi7, lo8, be32[0..3], 0x00}
 *      * _IOWR('z', 0x37, uint32_t) (LASER_LEASE): dead-man lease on 0x4400
 *  - Uses OEM 15-bit FPP word addresses (0x0000..0x4eff) verified from
 *    xpondrvARM32.bin g_fpp_reg_info (2,545 entries, Get_Chip_Name() == 2).
 */

#define FPGA132_IOC_READ		0x35U
#define FPGA132_IOC_WRITE		0x36U
#define FPGA132_IOC_LASER_LEASE		_IOWR('z', 0x37, uint32_t)
#define FPGA132_MAX_REG			0x4effU

struct fpga132_kreq {
	uint8_t bus;
	uint8_t cs;
	uint8_t frame[7];
	uint8_t pad[3];
	uint32_t val_le;
};
_Static_assert(sizeof(struct fpga132_kreq) == 16, "OEM 16-byte peripheral kreq");

/* Mod 0 (0x0000..0x001f): FPGA Global Control, UID & XADC Telemetry */
#define FPGA132_REG_VERSION_DATA	0x0000U
#define FPGA132_REG_CHECK_DATA		0x0001U
#define FPGA132_REG_INIT_STA		0x0005U
#define FPGA132_INIT_STA_READY_MASK	0x0015U
#define FPGA132_REG_OLT_LED0		0x0006U
#define FPGA132_REG_SERDES_RST_STA	0x0009U
#define FPGA132_REG_OPTICAL_STA		0x000aU
#define FPGA132_REG_XADC_TEMP		0x000fU
#define FPGA132_REG_UID0		0x0010U
#define FPGA132_REG_UID1		0x0011U
#define FPGA132_REG_UID2		0x0012U

/* Mod 1 (0x0100..0x011f): ETH_WRAP Companion 4-TPID Encapsulation */
#define FPGA132_REG_OMCI_CFG_DAH	0x0102U
#define FPGA132_REG_OMCI_CFG_DAL_SAH	0x0103U
#define FPGA132_REG_OMCI_CFG_SAL	0x0104U
#define FPGA132_REG_OMCI_CFG_TPID	0x0105U
#define FPGA132_REG_ETH_CFG_TPID	0x0106U

/* Mod 2 (0x0200..0x022f): DRSM / MIPC Packet Counters */
#define FPGA132_REG_XMAC_SOP_EOP_CNT	0x0201U

/* Mod 3 (0x0800..0x0809): 132 FPGA-Exclusive 2.5G PCS / GMII Bridge */
#define FPGA132_REG_PCS_STATUS_VEC	0x0805U
#define FPGA132_REG_PCS_CFG_VEC		0x0806U
#define FPGA132_REG_GII_CFG		0x0807U /* BIT1=gmii_tx_en, BIT0=gmii_rx_en */
#define FPGA132_GII_CFG_TX_RX_EN	0x00000003U
#define FPGA132_REG_2P5G_PKT_CNT	0x0809U

/* Mod 4 (0x2000..0x23ff): PUB / URSM Upstream Reassembly */
#define FPGA132_REG_URSM_IND_CMD	0x2005U
#define FPGA132_REG_URSM_IND_STA	0x2006U
#define FPGA132_REG_URSM_IND_DATA0	0x2007U
#define FPGA132_REG_RSMCON_0		0x2009U
#define FPGA132_REG_MOPC_EN		0x2313U

/* Mod 5 (0x4000..0x4eff): GPON GREG / GURX / GDTX / TDMDBA (Chip_Name == 2) */
#define FPGA132_REG_GPON_RST_HW		0x4030U
#define FPGA132_REG_GPON_RST_SOFT	0x4031U
#define FPGA132_REG_GPON_INIT_DONE	0x4035U
#define FPGA132_REG_GREG_XGPON_SEL	0x404aU
#define FPGA132_REG_ROGUE_CFG0		0x4055U
#define FPGA132_REG_GIANT_FRAME_EN	0x4064U
#define FPGA132_REG_OPT_CTRL_CFG	0x4065U

#define FPGA132_REG_URX_IND_CMD		0x4205U
#define FPGA132_REG_URX_IND_STA		0x4206U
#define FPGA132_REG_URX_IND_DATA0	0x4207U
#define FPGA132_REG_URX_HUNT_TIME	0x421bU
#define FPGA132_REG_URX_TRDIS		0x4220U
#define FPGA132_REG_URX_RXCFG		0x4221U
#define FPGA132_REG_URX_ALARMCFG	0x4222U
#define FPGA132_REG_URX_DEL_CFG0	0x4223U
#define FPGA132_REG_URX_WIN_CFG		0x4224U
#define FPGA132_REG_URX_PONRST		0x4225U
#define FPGA132_REG_UPPPFDT0		0x4226U
#define FPGA132_REG_UPPPFDT1		0x4227U
#define FPGA132_REG_UPPPFDT2		0x4228U
#define FPGA132_REG_UPPPFDT3		0x4229U
#define FPGA132_REG_UPPPFDT4		0x422aU
#define FPGA132_REG_UPPPFDT5		0x422bU
#define FPGA132_REG_UPPPFDTS		0x422cU
#define FPGA132_REG_RSSI_TRIG		0x422dU
#define FPGA132_REG_URX_PLM_CRC_FIL_EN	0x422fU
#define FPGA132_REG_PLOAMU_ERR		0x4233U
#define FPGA132_REG_PLOAMU_OK		0x4234U
#define FPGA132_REG_URX_INIT_DONE	0x4236U
#define FPGA132_REG_URX_GASP		0x4238U
#define FPGA132_REG_URX_PON_201		0x4251U
#define FPGA132_REG_URX_BIP_ERR		0x4270U
#define FPGA132_REG_URX_NBCDR		0x428bU
#define FPGA132_REG_URX_OPT_RSTCFG	0x4290U
#define FPGA132_REG_URX_BCDR_RSTCFG	0x4291U
#define FPGA132_REG_UGTC_BURST_CNT	0x42a0U
#define FPGA132_REG_UGTC_PLOAM_CNT	0x42a2U
#define FPGA132_REG_URX_AES_SM4		0x42bcU

#define FPGA132_REG_DTX_TX_CFG		0x4400U /* BIT5=bit_order,BIT4=aes,BIT2=scr,BIT1=txen,BIT0=pondis */
#define FPGA132_DTX_PONDIS_SOFT		(1U << 0)
#define FPGA132_DTX_TXEN		(1U << 1)
#define FPGA132_DTX_LASER_OFF_SAFE	0x00000005U
#define FPGA132_DTX_LASER_ON_CFG	0x00000036U
#define FPGA132_REG_DTX_SUPERCNT	0x4401U
#define FPGA132_REG_DTX_TX_STA		0x4403U
#define FPGA132_REG_DTX_IND_CMD		0x4405U
#define FPGA132_REG_DTX_IND_STA		0x4406U
#define FPGA132_REG_DTX_IND_DATA0	0x4407U
#define FPGA132_REG_DTX_PSYNC_CFG	0x4410U
#define FPGA132_REG_PLOAMD_CTRL		0x44a0U
#define FPGA132_REG_PLOAMD_DATA0	0x44a1U
#define FPGA132_REG_PLOAMD_DATA1	0x44a2U
#define FPGA132_REG_PLOAMD_DATA2	0x44a3U
#define FPGA132_REG_PLOAMD_STA		0x44a4U

#define FPGA132_REG_DBA_BWMCMD		0x4a05U
#define FPGA132_REG_DBA_BWMST		0x4a06U
#define FPGA132_REG_DBA_BWMDAT0		0x4a07U
#define FPGA132_REG_DBA_BWMDAT1		0x4a08U
#define FPGA132_REG_DBA_BWMDAT(n)	(0x4a07U + (n))
#define FPGA132_REG_DBA_CYCMAPA_G	0x4a40U
#define FPGA132_REG_DBA_CYCMAPB_G	0x4a42U
#define FPGA132_REG_DBA_CBAC		0x4a44U
#define FPGA132_REG_DBA_TMCTRL		0x4a45U
#define FPGA132_REG_DBA_CBAS		0x4a80U
#define FPGA132_REG_DBA_SWITCH_REQ_ACK	0x4a82U
#define FPGA132_REG_DBA_EOM_EOF_CNT	0x4a85U
#define FPGA132_REG_DBA_SYM_GPON_CFG	0x4a8cU
#define FPGA132_REG_DBA_ACCESS1		0x4ac0U
#define FPGA132_REG_DBA_ACCESS2		0x4ac1U
#define FPGA132_REG_DBA_OCFG		0x4ac2U
#define FPGA132_REG_DBA_ASC_CFG		0x4ac3U
#define FPGA132_REG_DBA_SU_CFG1		0x4ac7U
#define FPGA132_REG_DBA_SU_CFG2		0x4ac8U
#define FPGA132_REG_DBA_SU_CFG3		0x4ac9U
#define FPGA132_REG_DBA_CPU_CTRL	0x4acaU
#define FPGA132_REG_DBA_BR_CFG0		0x4acbU
#define FPGA132_REG_DBA_BR_CFG1		0x4accU
#define FPGA132_REG_DBA_NEW_HEADER	0x4acfU
#define FPGA132_REG_DBA_PLOAM_CTRL	0x4ad2U
#define FPGA132_REG_DBA_TCONT_EN	0x4ad3U
#define FPGA132_REG_DBA_PLO_BYTE_G	0x4ad4U
#define FPGA132_REG_DBA_CHS		0x4b00U
#define FPGA132_REG_DBA_CTRL_STA1	0x4b01U
#define FPGA132_REG_DBA_CTRL_STA2	0x4b02U
#define FPGA132_REG_DBA_SU_ALARM	0x4b0dU
#define FPGA132_REG_DBA_SU_DBG2		0x4b10U
#define FPGA132_REG_DBA_ASC_STA3	0x4b14U
#define FPGA132_REG_DBA_BR_STA1		0x4b15U

bool fpga132_detect_platform(void);
void fpga132_refresh_sysfs_telemetry(struct fttr_ctx *ctx);
int fpga132_reg_read(struct fttr_ctx *ctx, uint32_t reg, uint32_t *val);
int fpga132_reg_write(struct fttr_ctx *ctx, uint32_t reg, uint32_t val);
int fpga132_olt_diag(void);
int fpga132_olt_hw_init(struct fttr_ctx *ctx);
bool fpga132_olt_poll_standby(struct fttr_ctx *ctx);
int fpga132_olt_set_laser(struct fttr_ctx *ctx, bool on);
bool fpga132_olt_is_laser_dark(struct fttr_ctx *ctx, uint32_t *raw_out);
void fpga132_laser_lease_feed(struct fttr_ctx *ctx);
void fpga132_olt_laser_lease_lost(struct fttr_ctx *ctx);
void fpga132_olt_drop_onus(struct fttr_ctx *ctx);
void fpga132_olt_relight_complete(struct fttr_ctx *ctx);
void fpga132_olt_relock_reset(struct fttr_ctx *ctx);
const char *fpga132_laser_lease_name(const struct fttr_ctx *ctx);
bool fpga132_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx);
int fpga132_olt_onu_stats(struct fttr_ctx *ctx, unsigned int id,
			  struct zx201_onu_stats *stats);
int fpga132_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate);
int fpga132_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id);
void fpga132_led_update(struct fttr_ctx *ctx);
void fpga132_olt_open_service(struct fttr_ctx *ctx, struct fttr_onu *o);
void fpga132_olt_auth_policy_changed(struct fttr_ctx *ctx);
int fpga132_olt_reauth(struct fttr_ctx *ctx, int onu_id);
void fpga132_olt_drift_tick(struct fttr_ctx *ctx);
const char *fpga132_native_profile(const struct fttr_ctx *ctx);
void fpga132_olt_los_tick(struct fttr_ctx *ctx);
int fpga132_olt_eqd_nudge(struct fttr_ctx *ctx, int onu_id, int bits);
uint32_t fpga132_dba_reg_addr(unsigned int i);
void fpga132_dba_guard_reset(void);
void fpga132_dba_cfg_changed(struct fttr_ctx *ctx);
int fpga132_dba_manual_static(struct fttr_ctx *ctx);
int fpga132_dba_test_block(struct fttr_ctx *ctx);

#endif /* FPGA132_OLT_H */
