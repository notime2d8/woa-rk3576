/*
 * Rockchip SPDIF transmitter, as RK3576's spdif_tx3 (the DisplayPort
 * controller's audio input).  Offsets and fields from the vendor kernel's
 * sound/soc/rockchip/rockchip_spdif.h ("rockchip,rk3576-spdif" is handled as
 * "rockchip,rk3568-spdif").  Only what csaudiork3x uses is defined.
 */
#ifndef _ROCKCHIP_SPDIF_REGS_H
#define _ROCKCHIP_SPDIF_REGS_H

#define SPDIF_CFGR          0x0000
#define SPDIF_SDBLR         0x0004
#define SPDIF_DMACR         0x0008
#define SPDIF_INTCR         0x000c
#define SPDIF_INTSR         0x0010
#define SPDIF_XFER          0x0018
#define SPDIF_SMPDR         0x0020
#define SPDIF_VLDFR(n)      (0x0060 + (n) * 4)
#define SPDIF_CHNSR(n)      (0x00c0 + (n) * 4)

/* CFGR */
#define SPDIF_CFGR_CLK_DIV(div)     (((div) - 1u) << 16)    /* bit clock = mclk / div */
#define SPDIF_CFGR_CLK_DIV_MASK     (0xffu << 16)
#define SPDIF_CFGR_CLR              (1u << 7)               /* clears the transmit logic, self-clearing */
#define SPDIF_CFGR_CSE              (1u << 6)               /* send the channel status registers */
#define SPDIF_CFGR_VFE              (1u << 4)               /* send the validity registers */
#define SPDIF_CFGR_ADJ_LEFT         (1u << 3)               /* sample in the word's upper bits */
#define SPDIF_CFGR_HALFWORD         (1u << 2)
#define SPDIF_CFGR_VDW_24           (2u << 0)
#define SPDIF_CFGR_VDW_MASK         (0xfu << 0)

/* DMACR */
#define SPDIF_DMACR_TDE             (1u << 5)
#define SPDIF_DMACR_TDL(level)      ((level) << 0)          /* request at or below level */
#define SPDIF_DMACR_TDL_MASK        0x1fu

/* XFER */
#define SPDIF_XFER_TXS              (1u << 0)

#endif
