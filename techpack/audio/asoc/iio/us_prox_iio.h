/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Xiaomi ultrasound proximity IIO device (us_prox_iio.ko, CONFIG_MIUS_IIO):
 * internal interfaces between us_prox.c and its own kfifo buffer
 * (kefifo_buf.c), plus the data entry point exported to the ultrasound
 * driver, as on the Xiaomi taoyao 5.4 kernel.
 */
#ifndef __US_PROX_IIO_H__
#define __US_PROX_IIO_H__

struct iio_buffer;

/* kefifo_buf.c: private copy of the IIO kfifo buffer (IIO_KFIFO_BUF is off) */
struct iio_buffer *iio_kefifo_allocate(void);
void iio_kefifo_free(struct iio_buffer *r);

/* us_prox.c: push a proximity event (0 = far, else near) to the buffer */
int us_afe_callback(int data);

#endif /* __US_PROX_IIO_H__ */
