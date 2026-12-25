/*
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

/*
 * A client asks for the keyboard after the seat lost it (the request was on
 * its way when the last keyboard went, as when a remote desktop session is
 * replaced), and keeps the object until the seat has a keyboard again: the
 * compositor must cope with it, and the object must end up with the key
 * repeat of the settings.
 */

#include "config.h"

#include <glib.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wayland-test-client-utils.h"

static struct wl_seat *seat;
static uint32_t seat_capabilities;
static int32_t repeat_rate = -1;

static void
handle_capabilities (void           *user_data,
                     struct wl_seat *wl_seat,
                     uint32_t        capabilities)
{
  seat_capabilities = capabilities;
}

static void
handle_name (void           *user_data,
             struct wl_seat *wl_seat,
             const char     *name)
{
}

static const struct wl_seat_listener seat_listener = {
  handle_capabilities,
  handle_name,
};

static void
handle_keymap (void               *user_data,
               struct wl_keyboard *keyboard,
               uint32_t            format,
               int32_t             fd,
               uint32_t            size)
{
  close (fd);
}

static void
handle_enter (void               *user_data,
              struct wl_keyboard *keyboard,
              uint32_t            serial,
              struct wl_surface  *surface,
              struct wl_array    *keys)
{
}

static void
handle_leave (void               *user_data,
              struct wl_keyboard *keyboard,
              uint32_t            serial,
              struct wl_surface  *surface)
{
}

static void
handle_key (void               *user_data,
            struct wl_keyboard *keyboard,
            uint32_t            serial,
            uint32_t            time,
            uint32_t            key,
            uint32_t            state)
{
}

static void
handle_modifiers (void               *user_data,
                  struct wl_keyboard *keyboard,
                  uint32_t            serial,
                  uint32_t            depressed,
                  uint32_t            latched,
                  uint32_t            locked,
                  uint32_t            group)
{
}

static void
handle_repeat_info (void               *user_data,
                    struct wl_keyboard *keyboard,
                    int32_t             rate,
                    int32_t             delay)
{
  repeat_rate = rate;
}

static const struct wl_keyboard_listener keyboard_listener = {
  handle_keymap,
  handle_enter,
  handle_leave,
  handle_key,
  handle_modifiers,
  handle_repeat_info,
};

static void
handle_global (void               *user_data,
               struct wl_registry *registry,
               uint32_t            id,
               const char         *interface,
               uint32_t            version)
{
  if (g_strcmp0 (interface, wl_seat_interface.name) == 0)
    {
      seat = wl_registry_bind (registry, id, &wl_seat_interface, 5);
      wl_seat_add_listener (seat, &seat_listener, NULL);
    }
}

static void
handle_global_remove (void               *user_data,
                      struct wl_registry *registry,
                      uint32_t            name)
{
}

static const struct wl_registry_listener registry_listener = {
  handle_global,
  handle_global_remove,
};

static void
wait_for_keyboard_capability (WaylandDisplay *display,
                              gboolean        expected)
{
  while (!!(seat_capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != expected)
    wayland_display_dispatch (display);
}

int
main (int    argc,
      char **argv)
{
  g_autoptr (WaylandDisplay) display = NULL;
  struct wl_registry *registry;
  struct wl_keyboard *keyboard;

  display = wayland_display_new (WAYLAND_DISPLAY_CAPABILITY_TEST_DRIVER);
  registry = wl_display_get_registry (display->display);
  wl_registry_add_listener (registry, &registry_listener, NULL);
  wl_display_roundtrip (display->display);
  g_assert_nonnull (seat);
  wait_for_keyboard_capability (display, TRUE);

  /* The test takes the last keyboard away */
  test_driver_sync_point (display->test_driver, 0, NULL);
  wait_for_keyboard_capability (display, FALSE);

  keyboard = wl_seat_get_keyboard (seat);
  wl_keyboard_add_listener (keyboard, &keyboard_listener, NULL);
  g_assert_cmpint (wl_display_roundtrip (display->display), !=, -1);

  /* The test adds a keyboard again */
  test_driver_sync_point (display->test_driver, 1, NULL);
  wait_for_keyboard_capability (display, TRUE);
  g_assert_cmpint (wl_display_roundtrip (display->display), !=, -1);
  g_assert_cmpint (repeat_rate, >, 0);

  wl_keyboard_release (keyboard);
  wl_seat_release (seat);
  wl_registry_destroy (registry);
  g_assert_cmpint (wl_display_roundtrip (display->display), !=, -1);

  return EXIT_SUCCESS;
}
