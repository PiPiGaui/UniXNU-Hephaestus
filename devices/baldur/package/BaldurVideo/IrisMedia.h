/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Stateful V4L2-style Iris VPU 4.0 hardware decoder media interface consumed by
 * VtHost.cpp (macOS 27.3 VideoToolbox paravirtualized decoder bridge).
 */
#ifndef QCOM_IRIS_MEDIA_H
#define QCOM_IRIS_MEDIA_H

#include <stdbool.h>
#include <stdint.h>

class IOMemoryDescriptor;

enum : unsigned {
	IrisMediaDecoder = 0,
	IrisMediaDevices = 1,
};

unsigned    iris_media_devices(void);
bool        iris_media_is_up(unsigned device);
const char *iris_media_card(unsigned device);
void        iris_media_set_sink(unsigned device,
                                void (*sink)(void *context, const uint8_t *event, uint32_t size),
                                void *context);
int         iris_media_open(unsigned device, uint32_t *session);
int         iris_media_close(unsigned device, uint32_t session);
int         iris_media_ioctl(unsigned device, uint32_t session, uint32_t code,
                             void *payload, uint32_t out, uint32_t in);
int         iris_media_qbuf(unsigned device, uint32_t session, void *v4l2_buffer,
                            IOMemoryDescriptor *memory);

#endif /* QCOM_IRIS_MEDIA_H */
