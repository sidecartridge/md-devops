/* The SD card driver (fatfs-sdk) as test_sdcard.c fakes it: what
 * rp/src/sdcard.c uses of it. The host build has no SD driver; its FatFs is a
 * folder. */
#ifndef EMU_TESTS_DISKIO_H
#define EMU_TESTS_DISKIO_H

#include <stdbool.h>
#include <stddef.h>

#include "ff.h"
#include "sd_card.h"

typedef enum { RES_OK = 0, RES_ERROR, RES_WRPRT, RES_NOTRDY, RES_PARERR } DRESULT;
DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count);

struct spi_t {
  unsigned baud_rate;
};
typedef struct {
  spi_t *spi;
} sd_spi_if_t;
struct sd_card_t {
  bool use_card_detect;
  sd_spi_if_t *spi_if_p;
  void (*deinit)(sd_card_t *card);
};

size_t sd_get_num(void);
sd_card_t *sd_get_by_num(size_t num);
bool sd_init_driver(void);

#endif
