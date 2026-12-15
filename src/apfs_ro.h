/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CELLULAR_MAV10_APFS_RO_H
#define CELLULAR_MAV10_APFS_RO_H

#include <stddef.h>
#include <stdint.h>

struct mav10_image {
	uint32_t id;
	char name[32];
	uint8_t *data;
	size_t len;
};

struct mav10_fw_set {
	struct mav10_image *images;
	size_t n_images;
	uint8_t *bbticket;
	size_t bbticket_len;
};

int mav10_load_from_apfs(const char *blk_path, struct mav10_fw_set *out);
int mav10_load_from_dir(const char *dir_path, struct mav10_fw_set *out);
const struct mav10_image *mav10_find_image(const struct mav10_fw_set *fw, uint32_t id);
void mav10_fw_free(struct mav10_fw_set *fw);
int mav10_selftest_apfs(void);

#endif
