/*
 * mutter-rt: the actor of a mirror window in the UI role
 * (docs/rt-compositor.md, phase 2). It has no surface: the core draws the
 * window; the UI positions the actor (the shell's clones, animations).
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

#include "compositor/meta-window-actor-private.h"

#define META_TYPE_WINDOW_ACTOR_MIRROR (meta_window_actor_mirror_get_type ())
G_DECLARE_FINAL_TYPE (MetaWindowActorMirror,
                      meta_window_actor_mirror,
                      META, WINDOW_ACTOR_MIRROR,
                      MetaWindowActor)
