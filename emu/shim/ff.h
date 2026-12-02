/* File: ff.h
 * Description: EmuMD's FatFs, plus f_utime(), which GEMDRIVE's Fdatime
 * calls and EmuMD's FatFs does not have (emu/standins.c).
 */
#ifndef DEVOPS_EMU_SHIM_FF_H
#define DEVOPS_EMU_SHIM_FF_H
#include_next "ff.h"
FRESULT f_utime(const TCHAR *path, const FILINFO *fno);
#endif
