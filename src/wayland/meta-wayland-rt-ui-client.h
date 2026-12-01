/*
 * mutter-rt: the UI role.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <glib.h>

#include "wayland/meta-wayland-types.h"

/* TRUE in the UI role (the core started this process with
 * MUTTER_RT_CORE_SOCKET): connects to the core once the context has started
 * and mirrors its windows (core/window-mirror.h). */
gboolean meta_wayland_rt_ui_client_init (MetaWaylandCompositor *compositor);

/* the default lead of the presentation the UI's views are told before the
 * core said it took their frame, µs */
#define META_RT_UI_CORE_LEAD_US 1000

/* MUTTER_RT_UI_CORE_LEAD's value, µs; unset or not valid:
 * META_RT_UI_CORE_LEAD_US */
int64_t meta_rt_ui_core_lead_from_env (const char *value);
