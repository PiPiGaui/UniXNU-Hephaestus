/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * BaldurAudio Glue & Startup Orchestrator.
 */
#include <stdint.h>
#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurAudio.h"
#include "wuji_adsp_iface.h"
#include "wuji_audio.h"

extern "C" volatile uint32_t baldur_aoss_qmp_owner = 0U;

extern "C" void
baldur_audio_start(void)
{
	/* Release WCD9395 mic codec reset (TLMM GPIO 161, active-low -> drive HIGH) */
	(void)baldur_tlmm_config_gpio(BALDUR_AUDIO_WCD_RST_GPIO, true, true, 0U, 7U);

	/* Start audio worker FIRST so "adsp_apps" GLINK channel is pre-registered before
	 * ADSP PAS cold-boots (prevents dropping ADSP's initial OPEN handshake). */
	wuji_audio_start();
	wuji_adsp_start();
}
