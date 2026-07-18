/*
 * Copyright 2026 Saketh Reddy <reddy.saketh@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "fu-backend.h"

#define FU_TYPE_FLOSS_BACKEND (fu_floss_backend_get_type())
G_DECLARE_FINAL_TYPE(FuFlossBackend, fu_floss_backend, FU, FLOSS_BACKEND, FuBackend)

FuBackend *
fu_floss_backend_new(FuContext *ctx) G_GNUC_NON_NULL(1);
