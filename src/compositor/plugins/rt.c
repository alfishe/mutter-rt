/*
 * mutter-rt's plugin for the core: no
 * effects, no background, no JS. Every plugin hook it leaves out (map,
 * destroy, minimize, unminimize, size change, workspace switch) finishes
 * at once in mutter itself: nothing on the core waits for an animation.
 * Backgrounds and decorations come from the UI process, as layers.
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

#include "config.h"

#include <gio/gio.h>
#include <gmodule.h>

#include "clutter/clutter.h"
#include "meta/display.h"
#include "meta/meta-backend.h"
#include "meta/meta-context.h"
#include "meta/meta-plugin.h"
#include "meta/util.h"

#define META_TYPE_RT_PLUGIN (meta_rt_plugin_get_type ())

typedef struct _MetaRtPlugin
{
  MetaPlugin parent;
} MetaRtPlugin;

typedef struct _MetaRtPluginClass
{
  MetaPluginClass parent_class;
} MetaRtPluginClass;

META_PLUGIN_DECLARE (MetaRtPlugin, meta_rt_plugin);

static const MetaPluginInfo info = {
  .name = "mutter-rt core",
  .version = "1",
  .author = "mutter-rt",
  .license = "GPL",
  .description = "The core of mutter-rt: no effects, the UI in its own process",
};

static void
init_keymap (MetaBackend *backend)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GDBusProxy) proxy = NULL;
  g_autoptr (GVariant) result = NULL;
  g_autoptr (GVariant) props = NULL;
  g_autofree char *x11_layout = NULL;
  g_autofree char *x11_options = NULL;
  g_autofree char *x11_variant = NULL;
  g_autofree char *x11_model = NULL;

  proxy = g_dbus_proxy_new_for_bus_sync (G_BUS_TYPE_SYSTEM,
                                         (G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
                                          G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS),
                                         NULL,
                                         "org.freedesktop.locale1",
                                         "/org/freedesktop/locale1",
                                         "org.freedesktop.DBus.Properties",
                                         NULL,
                                         &error);
  if (!proxy)
    {
      g_warning ("Failed to acquire org.freedesktop.locale1 proxy: %s",
                 error->message);
      return;
    }

  result = g_dbus_proxy_call_sync (proxy,
                                   "GetAll",
                                   g_variant_new ("(s)",
                                                  "org.freedesktop.locale1"),
                                   G_DBUS_CALL_FLAGS_NONE,
                                   100,
                                   NULL,
                                   &error);
  if (!result)
    {
      g_warning ("Failed to retrieve locale properties: %s", error->message);
      return;
    }

  props = g_variant_get_child_value (result, 0);
  if (!props)
    {
      g_warning ("No locale properties found");
      return;
    }

  if (!g_variant_lookup (props, "X11Layout", "s", &x11_layout))
    x11_layout = g_strdup ("us");

  if (!g_variant_lookup (props, "X11Options", "s", &x11_options))
    x11_options = g_strdup ("");

  if (!g_variant_lookup (props, "X11Variant", "s", &x11_variant))
    x11_variant = g_strdup ("");

  if (!g_variant_lookup (props, "X11Model", "s", &x11_model))
    x11_model = g_strdup ("");

  meta_backend_set_keymap (backend,
                           x11_layout,
                           x11_variant,
                           x11_options,
                           x11_model);
}

static void
start (MetaPlugin *plugin)
{
  MetaDisplay *display = meta_plugin_get_display (plugin);
  MetaBackend *backend = meta_context_get_backend (meta_display_get_context (display));

  if (meta_is_wayland_compositor ())
    init_keymap (backend);
  clutter_actor_show (meta_get_stage_for_display (display));
}

static const MetaPluginInfo *
plugin_info (MetaPlugin *plugin)
{
  return &info;
}

static void
meta_rt_plugin_class_init (MetaRtPluginClass *klass)
{
  MetaPluginClass *plugin_class = META_PLUGIN_CLASS (klass);

  plugin_class->start = start;
  plugin_class->plugin_info = plugin_info;
}

static void
meta_rt_plugin_init (MetaRtPlugin *self)
{
}
