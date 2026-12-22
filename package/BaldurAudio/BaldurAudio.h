/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Audio Subsystem Entry Point (ADSP PAS + AudioReach GPR + Dual AW882xx PID 0x2308
 * SmartPA + WCD9395 + macOS 27.3 CoreAudio HAL Service).
 */
#ifndef BALDUR_AUDIO_H
#define BALDUR_AUDIO_H

#ifdef __cplusplus
extern "C" {
#endif

void baldur_audio_start(void);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_AUDIO_H */
