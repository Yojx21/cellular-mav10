/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CELLULAR_MAV10_RMNET_NL_H
#define CELLULAR_MAV10_RMNET_NL_H

#include "qmi.h"

#include <stdint.h>

int mav10_rmnet_prepare_parent(const char *parent_if);
int mav10_rmnet_setup(const char *parent_if, const char *rmnet_if,
		      uint16_t mux_id, const struct mav10_net_cfg *cfg);

#endif
