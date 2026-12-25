/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CELLULAR_MAV10_SAHARA_H
#define CELLULAR_MAV10_SAHARA_H

#include "apfs_ro.h"

int mav10_sahara_boot(const char *sahara_path, const char *tty_path,
		      const char *cdc_wdm_path, const struct mav10_fw_set *fw);

#endif
