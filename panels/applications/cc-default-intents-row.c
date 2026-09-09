/*
 * Copyright 2026 Para-Real Ltd.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <gio/gdesktopappinfo.h>

#include "cc-default-apps-row.h"
#include "cc-default-intents-row.h"

struct _CcDefaultIntentsRow {
    AdwComboRow parent_instance;

    char *intent;

    GAppInfoMonitor *app_info_monitor;
    GListStore *model;
};

G_DEFINE_FINAL_TYPE (CcDefaultIntentsRow, cc_default_intents_row, ADW_TYPE_COMBO_ROW)

enum {
    PROP_0,
    PROP_INTENT,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
cc_default_intents_row_get_property (GObject *object, unsigned int prop_id, GValue *value, GParamSpec *pspec)
{
    CcDefaultIntentsRow *self = CC_DEFAULT_INTENTS_ROW (object);

    switch (prop_id) {
    case PROP_INTENT:
        g_value_set_string (value, self->intent);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
cc_default_intents_row_set_property (GObject *object, unsigned int prop_id, const GValue *value, GParamSpec *pspec)
{
    CcDefaultIntentsRow *self = CC_DEFAULT_INTENTS_ROW (object);

    switch (prop_id) {
    case PROP_INTENT:
        /* Construct-only. May not be `NULL`. */
        g_return_if_fail (self->intent == NULL);
        self->intent = g_value_dup_string (value);
        g_assert (self->intent != NULL);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
cc_default_intents_row_dispose (GObject *object)
{
    CcDefaultIntentsRow *self = CC_DEFAULT_INTENTS_ROW (object);

    g_clear_object (&self->app_info_monitor);
    g_clear_object (&self->model);

    G_OBJECT_CLASS (cc_default_intents_row_parent_class)->dispose (object);
}

static void
cc_default_intents_row_finalize (GObject *object)
{
    CcDefaultIntentsRow *self = CC_DEFAULT_INTENTS_ROW (object);

    g_clear_pointer (&self->intent, g_free);

    G_OBJECT_CLASS (cc_default_intents_row_parent_class)->finalize (object);
}

static void
notify_selected_item_cb (CcDefaultIntentsRow *self)
{
    GDesktopAppInfo *info;
    g_autoptr(GError) error = NULL;

    info = G_DESKTOP_APP_INFO (adw_combo_row_get_selected_item (ADW_COMBO_ROW (self)));

    if (!info)
        return;

    if (!g_desktop_app_info_set_as_default_for_intent (info, self->intent, NULL, &error)) {
        g_warning ("Failed to set '%s' as the default intent handler for '%s': %s",
                   g_app_info_get_name (G_APP_INFO (info)), self->intent, error->message);
    } else {
        g_debug ("Set '%s' as the default intent handler for '%s'", g_app_info_get_name (G_APP_INFO (info)),
                 self->intent);
    }
}

static void
populate_applications (CcDefaultIntentsRow *self)
{
    g_autofree GAppInfo **intents = NULL;

    g_signal_handlers_block_by_func (self, notify_selected_item_cb, NULL);

    g_list_store_remove_all (self->model);
    intents = g_desktop_app_info_get_for_intent (self->intent, NULL, NULL);

    for (size_t i = 0; intents != NULL && intents[i] != NULL; i++) {
        g_autoptr(GAppInfo) app = NULL;

        app = intents[i];

        if (!G_IS_DESKTOP_APP_INFO (app))
            continue;

        g_list_store_append (self->model, app);
    }

    g_signal_handlers_unblock_by_func (self, notify_selected_item_cb, NULL);
}

static void
app_info_monitor_changed_cb (CcDefaultIntentsRow *self)
{
    populate_applications (self);
}

static void
cc_default_intents_row_constructed (GObject *object)
{
    CcDefaultIntentsRow *self;
    g_autoptr(GtkListItemFactory) list_factory = NULL;
    g_autoptr(GtkExpression) name_expr = NULL;

    G_OBJECT_CLASS (cc_default_intents_row_parent_class)->constructed (object);

    self = CC_DEFAULT_INTENTS_ROW (object);

    self->model = g_list_store_new (G_TYPE_DESKTOP_APP_INFO);

    self->app_info_monitor = g_app_info_monitor_get ();
    g_signal_connect_object (self->app_info_monitor, "changed", G_CALLBACK (app_info_monitor_changed_cb), self,
                             G_CONNECT_SWAPPED);

    populate_applications (self);

    list_factory = cc_default_apps_row_create_list_factory (ADW_COMBO_ROW (self));
    adw_combo_row_set_list_factory (ADW_COMBO_ROW (self), list_factory);

    name_expr = cc_default_apps_row_create_name_expression ();
    adw_combo_row_set_expression (ADW_COMBO_ROW (self), name_expr);

    adw_combo_row_set_model (ADW_COMBO_ROW (self), G_LIST_MODEL (self->model));

    g_signal_connect (self, "notify::selected-item", G_CALLBACK (notify_selected_item_cb), NULL);
}

static void
cc_default_intents_row_class_init (CcDefaultIntentsRowClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->get_property = cc_default_intents_row_get_property;
    object_class->set_property = cc_default_intents_row_set_property;
    object_class->constructed = cc_default_intents_row_constructed;
    object_class->dispose = cc_default_intents_row_dispose;
    object_class->finalize = cc_default_intents_row_finalize;

    properties[PROP_INTENT] = g_param_spec_string ("intent", NULL, NULL, NULL,
                                                   G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
cc_default_intents_row_init (CcDefaultIntentsRow *self)
{
}
