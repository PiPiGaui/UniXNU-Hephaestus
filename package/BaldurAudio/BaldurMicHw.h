/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * WCD9395 + SoundWire swr2 + LPASS VA/TX Macro Dual Analog Microphone Driver.
 *
 * Verified TB323FU Hardware Path (baldur-audio.dtsi + tb323fu-audio-defaults + patch 0035):
 *   - Power:   L15B_E0 (1.8 V) + L1G_E0 (1.2 V) + B1B_E0 (vreg_bob1)
 *   - Reset:   Main TLMM GPIO 161 (active-low pulse LOW 30us -> HIGH 30us)
 *   - AMIC1:   MICBIAS1 (1.8 V) -> ADC1 (+22.5 dB, ADC_LP) -> WCD TX DP1 ch1 (BIT0)
 *              -> swr2 master port 3 lane 1 (SI=3, offset1=0) -> SWR_MIC4 -> TX DEC0
 *   - AMIC4:   MICBIAS4 (1.8 V) -> ADC3 (+22.5 dB, ADC_LP) -> WCD TX DP1 ch3 (BIT2)
 *              -> swr2 master port 3 lane 1 (SI=3, offset1=0) -> SWR_MIC6 -> TX DEC1
 *   - Tuning:  TX Macro decimator filter block 0x800 + 0x80*n (10 reg pairs -> -65 dBFS floor)
 */
#ifndef BALDUR_MIC_HW_H
#define BALDUR_MIC_HW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bring up WCD9395 supplies, GPIO161 reset, VA/TX macros, LPI TLMM swr_tx pins,
 * SoundWire v2 master (swr2), WCD9395 AMIC1 (+ AMIC4 when channels==2) in ADC_LP
 * mode (4.8 MHz), and enable the SoundWire capture stream on swr2 master port 3 lane 1.
 * Caller MUST already hold ADSP PRM votes: WUJI_AR_HW_MACRO, WUJI_AR_HW_DCODEC,
 * and WUJI_AR_CLK_ID_TX_CORE_MCLK (19.2 MHz).
 * Returns 0 on success, negative error code on failure. */
int  baldur_mic_hw_prepare(uint32_t channels);

/* Write TB323FU decimator filter tuning (0x800+0x80*n), enable TX macro DEC0
 * (and DEC1 when channels==2), set SWR TX clock 4.8 MHz (0x3405=0x11), and unmute.
 * Call AFTER ADSP CODEC_DMA_TX_3 BE GRAPH_PREPARE. */
int  baldur_mic_hw_start_dec(void);

/* Restore HPF corner frequency ~300 ms after decimator enable. */
void baldur_mic_hw_hpf_settle(void);

/* Mute/unmute active TX macro decimator digital PGA(s) while keeping SoundWire alive. */
void baldur_mic_hw_set_mute(int muted);

/* Diagnostic info: returns WCD9395 SoundWire slave dev number (0 if not prepared). */
uint32_t baldur_mic_hw_dev(void);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_MIC_HW_H */
