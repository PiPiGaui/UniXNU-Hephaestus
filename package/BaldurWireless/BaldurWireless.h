/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * WCN7860 Peach v2 Wi-Fi 7 (PCIe0 17cb:110e) & Brahma Bluetooth 6.0 (QUP3 SE5)
 * Kernel Entry Points.
 */
#ifndef BALDUR_WIRELESS_H
#define BALDUR_WIRELESS_H

#ifdef __cplusplus
extern "C" {
#endif

void baldur_wifi_start(void);
void baldur_bt_start(void);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_WIRELESS_H */
