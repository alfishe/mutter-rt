/*
 * mutter-rt: MetaWindowMirror, a window of the core in the UI process
 * (docs/rt-compositor.md, phase 2). The UI runs mutter-rt with gnome-shell
 * as stock; its windows are the core's, mirrored: state comes from the core
 * (applied with mutter's own code, so the shell sees the signals it would
 * see), requests of the shell go to the core instead of acting here.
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

#include "core/window-private.h"

/* the bits of mutter_rt_mirror_window_v1.flags */
enum
{
  META_MIRROR_FLAG_MINIMIZED = 1 << 0,
  META_MIRROR_FLAG_MAXIMIZED_H = 1 << 1,
  META_MIRROR_FLAG_MAXIMIZED_V = 1 << 2,
  META_MIRROR_FLAG_FULLSCREEN = 1 << 3,
  META_MIRROR_FLAG_ABOVE = 1 << 4,
  META_MIRROR_FLAG_ON_ALL_WORKSPACES = 1 << 5,
  META_MIRROR_FLAG_SKIP_TASKBAR = 1 << 6,
  META_MIRROR_FLAG_URGENT = 1 << 7,
  META_MIRROR_FLAG_DEMANDS_ATTENTION = 1 << 8,
  META_MIRROR_FLAG_DECORATED = 1 << 9,
  META_MIRROR_FLAG_RESIZEABLE = 1 << 10,
  META_MIRROR_FLAG_CAN_MINIMIZE = 1 << 11,
  META_MIRROR_FLAG_CAN_MAXIMIZE = 1 << 12,
  META_MIRROR_FLAG_CAN_CLOSE = 1 << 13,
  META_MIRROR_FLAG_CAN_MOVE = 1 << 14,
  META_MIRROR_FLAG_SKIP_FROM_WINDOW_LIST = 1 << 15,
  META_MIRROR_FLAG_OVERRIDE_REDIRECT = 1 << 16,
  META_MIRROR_FLAG_CLIENT_DECORATED = 1 << 17,
  META_MIRROR_FLAG_FOCUSABLE = 1 << 18,
  META_MIRROR_FLAG_MAPPED = 1 << 19,
  META_MIRROR_FLAG_APPEARS_FOCUSED = 1 << 20,
  META_MIRROR_FLAG_CAN_FULLSCREEN = 1 << 21,
};

typedef struct _MetaWindowMirrorState
{
  char *title;
  char *res_class;
  char *res_name;
  char *sandboxed_app_id;
  char *gtk_application_id;
  char *startup_id;
  char *gtk_unique_bus_name;
  char *gtk_application_object_path;
  char *gtk_window_object_path;
  char *gtk_app_menu_object_path;
  char *gtk_menubar_object_path;
  uint32_t window_type;
  uint32_t client_type;
  int32_t pid;
  uint32_t layer;
  MtkRectangle frame_rect;
  MtkRectangle buffer_rect;
  int32_t workspace;          /* -1: none */
  int32_t monitor;            /* -1: none */
  uint32_t flags;
  uint32_t transient_for;     /* the core's window id, 0: none */
  uint32_t user_time;
} MetaWindowMirrorState;

void meta_window_mirror_state_clear (MetaWindowMirrorState *state);
void meta_window_mirror_state_copy (MetaWindowMirrorState       *dest,
                                    const MetaWindowMirrorState *src);

typedef enum
{
  META_MIRROR_REQUEST_ACTIVATE,       /* a: timestamp */
  META_MIRROR_REQUEST_FOCUS,          /* a: timestamp */
  META_MIRROR_REQUEST_WORKSPACE,      /* a: index */
  META_MIRROR_REQUEST_MINIMIZE,       /* a: 1/0 */
  META_MIRROR_REQUEST_MAXIMIZE,       /* a: MetaMaximizeFlags */
  META_MIRROR_REQUEST_UNMAXIMIZE,     /* a: MetaMaximizeFlags */
  META_MIRROR_REQUEST_FULLSCREEN,     /* a: 1/0 */
  META_MIRROR_REQUEST_ABOVE,          /* a: 1/0 */
  META_MIRROR_REQUEST_STICK,          /* a: 1/0 */
  META_MIRROR_REQUEST_CLOSE,          /* a: timestamp */
  META_MIRROR_REQUEST_KILL,
  META_MIRROR_REQUEST_MOVE,           /* a, b: x, y */
  META_MIRROR_REQUEST_MOVE_RESIZE,    /* a, b, c, d: x, y, width, height */
  META_MIRROR_REQUEST_RAISE,
  META_MIRROR_REQUEST_LOWER,
  META_MIRROR_REQUEST_MONITOR,        /* a: index */
} MetaMirrorRequest;

/* The UI's connection to the core (meta-wayland-rt-ui-client.c). */
typedef struct _MetaWindowMirrorBackend
{
  void (* window_request) (gpointer          proxy,
                           MetaMirrorRequest request,
                           int               a,
                           int               b,
                           int               c,
                           int               d);
  void (* workspace_activate) (int      index,
                               uint32_t timestamp);
  void (* workspace_append) (uint32_t timestamp);
  void (* workspace_remove) (int      index,
                             uint32_t timestamp);
  void (* workspace_reorder) (int index,
                              int new_index);
  void (* set_struts) (GSList *struts);
  /* a keybinding of the UI's (mode: 0 added, 1 builtin overridden, -1
   * removed); all known ones again when the backend is set */
  void (* keybinding) (const char *name,
                       const char *schema,
                       uint32_t    flags,
                       int         mode);
} MetaWindowMirrorBackend;

/* The UI role: set at startup (before the shell's code runs). */
void meta_rt_ui_set_role (void);
gboolean meta_rt_ui_role (void);

/* the UI's stage: called for every offscreen view after it has been
 * painted (swap_region in framebuffer coordinates, empty: all), its frame
 * FRAME_COUNTER; TRUE: the frame's presentation comes from the core
 * (meta_stage_view_present_deferred), FALSE: the view presents it */
typedef gboolean (* MetaRtUiSwapHook) (ClutterStageView *view,
                                       CoglFramebuffer  *framebuffer,
                                       const MtkRegion  *swap_region,
                                       int64_t           frame_counter);
void meta_rt_ui_set_swap_hook (MetaRtUiSwapHook hook);
gboolean meta_rt_ui_call_swap_hook (ClutterStageView *view,
                                    CoglFramebuffer  *framebuffer,
                                    const MtkRegion  *swap_region,
                                    int64_t           frame_counter);

/* while the UI paints its below layer (the window group alone) */
void meta_rt_ui_set_below_pass (gboolean below_pass);
gboolean meta_rt_ui_below_pass (void);

/* the UI's keybindings, for the core (keybindings.c) */
void meta_window_mirror_keybinding_changed (const char *name,
                                            GSettings  *settings,
                                            uint32_t    flags,
                                            int         mode);

#define META_TYPE_WINDOW_MIRROR (meta_window_mirror_get_type ())
G_DECLARE_FINAL_TYPE (MetaWindowMirror, meta_window_mirror,
                      META, WINDOW_MIRROR, MetaWindow)

/* The UI role: set once the UI has connected to the core. */
void meta_window_mirror_set_backend (const MetaWindowMirrorBackend *backend);
const MetaWindowMirrorBackend * meta_window_mirror_get_backend (void);

/* While the core's state is applied, mutter's code runs as stock on the
 * mirrors (and requests it would make are not sent: the core decides). */
void meta_window_mirror_begin_apply (void);
void meta_window_mirror_end_apply (void);
gboolean meta_window_mirror_applying (void);

/* TRUE when the caller must not act: WINDOW is a mirror and the request
 * has been sent to the core. */
gboolean meta_window_mirror_intercept (MetaWindow        *window,
                                       MetaMirrorRequest  request,
                                       int                a,
                                       int                b,
                                       int                c,
                                       int                d);

/* TRUE in the UI role outside of meta_window_mirror_begin_apply (). */
gboolean meta_window_mirror_ui_requests (void);

MetaWindow * meta_window_mirror_new (MetaDisplay                 *display,
                                     uint32_t                     core_id,
                                     gpointer                     proxy,
                                     const MetaWindowMirrorState *state);
void meta_window_mirror_apply (MetaWindow                  *window,
                               const MetaWindowMirrorState *state);
void meta_window_mirror_drop_proxy (MetaWindow *window);

uint32_t meta_window_mirror_get_core_id (MetaWindow *window);
const MetaWindowMirrorState * meta_window_mirror_get_state (MetaWindow *window);

/* hooks in window.c */
void meta_window_mirror_override_features (MetaWindow *window);
gboolean meta_window_mirror_is_mapped (MetaWindow *window);
