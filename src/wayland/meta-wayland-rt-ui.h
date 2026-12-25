/*
 * mutter-rt: the core's side of the UI process (docs/rt-compositor.md,
 * phase 2): the private protocol mutter-rt-ui, the state mirror it sends,
 * the requests it takes, and the UI process it starts and supervises.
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

#include "meta/display.h"
#include "meta/window.h"
#include "wayland/meta-wayland-types.h"

/* Creates the global (for the UI process only) and, when
 * MUTTER_RT_UI_COMMAND is set, starts the UI process once the display is
 * there, restarting it when it dies or stops reading. */
void meta_wayland_rt_ui_init (MetaWaylandCompositor *compositor);

/* TRUE while the UI has grabbed input (input goes to its above layer, the
 * core runs no keybindings of its own) */
gboolean meta_wayland_rt_ui_is_modal (MetaWaylandCompositor *compositor);

/* a pointer motion or crossing, once the pointer's focus follows it: tells
 * the UI the motion behind the position on its layers (its barriers) */
void meta_wayland_rt_ui_pointer_motion (MetaWaylandCompositor *compositor,
                                        MetaWaylandSurface    *focus_surface,
                                        const ClutterEvent    *event);
void meta_wayland_rt_ui_pointer_focus_changed (MetaWaylandCompositor *compositor);

/* the window menu is the UI's: TRUE when it has been sent there */
gboolean meta_wayland_rt_ui_show_window_menu (MetaDisplay *display,
                                              MetaWindow  *window,
                                              int          menu,
                                              int          x,
                                              int          y);
