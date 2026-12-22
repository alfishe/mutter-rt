/*
 * mutter-rt: the layer role of the UI's surfaces in the core (the
 * mutter-rt-ui protocol's mutter_rt_layer_v1): a surface covering a
 * logical monitor, below all windows or above them.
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

#include "wayland/meta-wayland-actor-surface.h"

#define META_TYPE_WAYLAND_RT_LAYER (meta_wayland_rt_layer_get_type ())
G_DECLARE_FINAL_TYPE (MetaWaylandRtLayer,
                      meta_wayland_rt_layer,
                      META, WAYLAND_RT_LAYER,
                      MetaWaylandActorSurface)

typedef enum
{
  META_RT_LAYER_BELOW = 0,
  META_RT_LAYER_ABOVE = 1,
} MetaRtLayerPosition;

/* the role, its actor placed on MONITOR (index in the logical monitor
 * list, followed as the monitors change) */
gboolean meta_wayland_rt_layer_assign (MetaWaylandSurface  *surface,
                                       int                  monitor,
                                       MetaRtLayerPosition  position);

MetaRtLayerPosition meta_wayland_rt_layer_get_position (MetaWaylandRtLayer *layer);

void meta_wayland_rt_layer_set_clones (MetaWaylandRtLayer *layer,
                                       const int32_t      *values,
                                       int                 n);
MetaLogicalMonitor * meta_wayland_rt_layer_get_logical_monitor (MetaWaylandRtLayer *layer);
