/*
 * cc-users-page.c
 *
 * Copyright 2023 Red Hat Inc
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
 *
 * Author(s):
 *   Felipe Borges <felipeborges@gnome.org>
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "cc-users-page"

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "cc-add-user-dialog.h"
#include "cc-cannot-add-user-dialog.h"
#include "cc-enterprise-login-dialog.h"
#include "cc-list-row.h"
#include "cc-login-screen-settings-generated.h"
#include "cc-user-page.h"
#include "cc-users-page.h"
#include "shell/cc-window.h"
#include "user-utils.h"

#include <act/act.h>
#include <config.h>
#include <errno.h>
#include <gio/gio.h>
#include <glib/gi18n.h>
#include <gtk/gtk.h>
#include <locale.h>
#include <polkit/polkit.h>
#include <sys/types.h>

#define USER_ACCOUNTS_PERMISSION "org.gnome.controlcenter.user-accounts.administration"

#define GDM_LOGIN_SCREEN_SETTINGS_DBUS_NAME "org.gnome.DisplayManager.LoginScreenSettings"
#define GDM_LOGIN_SCREEN_SETTINGS_DBUS_PATH "/org/gnome/DisplayManager/LoginScreenSettings"
#define GDM_LOGIN_SCREEN_SETTINGS_UID_UNKNOWN ((uid_t) - 1)
#define GDM_LOGIN_SCREEN_SETTINGS_UID_NONE ((uid_t) 65534)

struct _CcUsersPage {
    CcPanel parent_instance;

    AdwButtonRow *add_user_button_row;
    AdwButtonRow *add_enterprise_user_button_row;
    CcUserPage *current_user_page;
    AdwNavigationView *navigation;
    GtkWidget *other_users_group;
    GtkListBox *user_list;
    GtkWidget *login_screen;
    AdwComboRow *login_screen_settings_user_row;

    GListStore *model;
    GPermission *permission;
    ActUserManager *user_manager;
    GdmLoginScreenSettings *gdm_login_screen_settings;
    uid_t login_screen_settings_uid;
    gboolean inhibit_set_login_screen_settings_user;
    gboolean login_screen_settings_user_pending;
};

G_DEFINE_FINAL_TYPE (CcUsersPage, cc_users_page, CC_TYPE_PANEL)

static void
cc_users_page_map (GtkWidget *widget)
{
    CcUsersPage *self = CC_USERS_PAGE (widget);
    GtkWidget *nav;

    GTK_WIDGET_CLASS (cc_users_page_parent_class)->map (widget);

    if (self->navigation != NULL)
        return;

    nav = gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_NAVIGATION_VIEW);
    if (nav != NULL)
        self->navigation = ADW_NAVIGATION_VIEW (nav);
}

static void
add_enterprise_user (CcUsersPage *self)
{
    CcEnterpriseLoginDialog *dialog = cc_enterprise_login_dialog_new ();

    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self));
}

static void
update_new_user_avatar_cb (CcUsersPage *self, ActUser *user)
{
    CcUserPage *page;
    AdwNavigationPage *visible;

    visible = adw_navigation_view_get_visible_page (self->navigation);
    if (CC_IS_USER_PAGE (visible))
        page = CC_USER_PAGE (visible);
    else
        page = self->current_user_page;

    cc_user_page_util_ensure_avatar (page, user);
}

static void
add_user (CcUsersPage *self)
{
    AdwDialog *dialog;

#ifdef CC_CANNOT_ADD_USERS
    dialog = ADW_DIALOG (cc_cannot_add_user_dialog_new ());
#else
    dialog = ADW_DIALOG (cc_add_user_dialog_new (self->permission));

    g_signal_connect_swapped (dialog, "user-added", G_CALLBACK (update_new_user_avatar_cb), self);
#endif

    adw_dialog_present (dialog, GTK_WIDGET (self));
}

static void
on_user_row_activated (CcUsersPage *self, AdwActionRow *row)
{
    CcUserPage *user_page;
    ActUser *user;
    uid_t uid;

    uid = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), "uid"));
    user = act_user_manager_get_user_by_id (act_user_manager_get_default (), uid);

    user_page = cc_user_page_new ();
    cc_user_page_set_user (user_page, user, self->permission);
    adw_navigation_view_push (self->navigation, ADW_NAVIGATION_PAGE (user_page));
}

static gchar *
get_real_or_user_name_dup (gpointer item)
{
    if (GTK_IS_STRING_OBJECT (item))
        return g_strdup (gtk_string_object_get_string (GTK_STRING_OBJECT (item)));

    return g_strdup (get_real_or_user_name (ACT_USER (item)));
}

static void
update_login_screen_settings_user_names (CcUsersPage *self)
{
    g_autoptr(GtkExpression) expression = NULL;

    /* Renewing the expression refreshes the default factory's cached labels. */
    expression =
        gtk_cclosure_expression_new (G_TYPE_STRING, NULL, 0, NULL, G_CALLBACK (get_real_or_user_name_dup), NULL, NULL);
    adw_combo_row_set_expression (self->login_screen_settings_user_row, expression);
}

static uid_t
get_login_screen_settings_user_uid (gpointer item)
{
    if (GTK_IS_STRING_OBJECT (item))
        return GDM_LOGIN_SCREEN_SETTINGS_UID_NONE;

    return act_user_get_uid (ACT_USER (item));
}

static void
update_login_screen_settings_user_sensitivity (CcUsersPage *self)
{
    gboolean is_loaded = FALSE;
    gboolean sensitive;

    if (self->user_manager != NULL)
        g_object_get (self->user_manager, "is-loaded", &is_loaded, NULL);

    sensitive = self->gdm_login_screen_settings != NULL
                && self->login_screen_settings_uid != GDM_LOGIN_SCREEN_SETTINGS_UID_UNKNOWN
                && gtk_widget_get_visible (self->login_screen) && is_loaded && self->permission != NULL
                && g_permission_get_allowed (self->permission) && !self->login_screen_settings_user_pending
                && !g_cancellable_is_cancelled (cc_panel_get_cancellable (CC_PANEL (self)));
    gtk_widget_set_sensitive (GTK_WIDGET (self->login_screen_settings_user_row), sensitive);
}

static void
update_login_screen_settings_user (CcUsersPage *self)
{
    uid_t uid = self->login_screen_settings_uid;
    GListModel *model = adw_combo_row_get_model (self->login_screen_settings_user_row);
    gboolean was_inhibited = self->inhibit_set_login_screen_settings_user;

    if (uid == GDM_LOGIN_SCREEN_SETTINGS_UID_UNKNOWN) {
        gtk_widget_set_visible (self->login_screen, FALSE);
        update_login_screen_settings_user_sensitivity (self);
        return;
    }

    for (guint i = 0; i < g_list_model_get_n_items (model); i++) {
        g_autoptr(GObject) item = g_list_model_get_item (model, i);

        if (get_login_screen_settings_user_uid (item) != uid)
            continue;

        self->inhibit_set_login_screen_settings_user = TRUE;
        adw_combo_row_set_selected (self->login_screen_settings_user_row, i);
        self->inhibit_set_login_screen_settings_user = was_inhibited;
        gtk_widget_set_visible (self->login_screen, TRUE);
        update_login_screen_settings_user_sensitivity (self);
        return;
    }

    g_warning ("Login screen settings UID %u is not in the users list; hiding the Login Screen group", (guint) uid);
    gtk_widget_set_visible (self->login_screen, FALSE);
    update_login_screen_settings_user_sensitivity (self);
}

static void
on_login_screen_settings_user_changed_cb (CcUsersPage *self)
{
    g_autofree gchar *name_owner = NULL;

    if (g_cancellable_is_cancelled (cc_panel_get_cancellable (CC_PANEL (self))))
        return;

    name_owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (self->gdm_login_screen_settings));
    if (name_owner == NULL)
        return;

    self->login_screen_settings_uid = gdm_login_screen_settings_get_user (self->gdm_login_screen_settings);
    update_login_screen_settings_user (self);
}

static void
on_gdm_login_screen_settings_ready_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CcUsersPage) self = CC_USERS_PAGE (user_data);
    g_autoptr(GdmLoginScreenSettings) proxy = NULL;
    g_autoptr(GError) error = NULL;

    proxy = gdm_login_screen_settings_proxy_new_for_bus_finish (result, &error);
    if (g_cancellable_is_cancelled (cc_panel_get_cancellable (CC_PANEL (self))))
        return;

    if (proxy == NULL) {
        g_warning ("Failed to create LoginScreenSettings proxy: %s", error->message);
        return;
    }

    g_set_object (&self->gdm_login_screen_settings, proxy);
    g_signal_connect_object (self->gdm_login_screen_settings, "notify::user",
                             G_CALLBACK (on_login_screen_settings_user_changed_cb), self, G_CONNECT_SWAPPED);
    on_login_screen_settings_user_changed_cb (self);
}

static void
on_set_user_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CcUsersPage) self = CC_USERS_PAGE (user_data);
    g_autoptr(GError) error = NULL;
    AdwDialog *dialog;

    self->login_screen_settings_user_pending = FALSE;

    if (gdm_login_screen_settings_call_set_user_finish (GDM_LOGIN_SCREEN_SETTINGS (source), result, &error)) {
        update_login_screen_settings_user (self);
        return;
    }

    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;

    update_login_screen_settings_user (self);

    g_warning ("Failed to call SetUser on LoginScreenSettings: %s", error->message);
    dialog = adw_alert_dialog_new (_("Failed to Change Login Screen Settings"), NULL);
    g_dbus_error_strip_remote_error (error);
    adw_alert_dialog_set_body (ADW_ALERT_DIALOG (dialog), error->message);
    adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "ok", _("_OK"), NULL);
    adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "ok");
    adw_dialog_present (dialog, GTK_WIDGET (self));
}

static void
set_login_screen_settings_user (CcUsersPage *self, uid_t uid)
{
    self->login_screen_settings_user_pending = TRUE;
    update_login_screen_settings_user_sensitivity (self);

    gdm_login_screen_settings_call_set_user (
        self->gdm_login_screen_settings, (guint) uid, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT,
        cc_panel_get_cancellable (CC_PANEL (self)), on_set_user_done, g_object_ref (self));
}

static void
on_login_screen_settings_user_selected (CcUsersPage *self)
{
    gpointer item;
    uid_t uid;

    if (self->inhibit_set_login_screen_settings_user
        || !gtk_widget_get_sensitive (GTK_WIDGET (self->login_screen_settings_user_row))
        || g_cancellable_is_cancelled (cc_panel_get_cancellable (CC_PANEL (self))))
        return;

    item = adw_combo_row_get_selected_item (self->login_screen_settings_user_row);
    if (item == NULL)
        return;

    uid = get_login_screen_settings_user_uid (item);
    if (uid == self->login_screen_settings_uid)
        return;

    set_login_screen_settings_user (self, uid);
}

static void
on_users_model_changed (CcUsersPage *self)
{
    gtk_widget_set_visible (self->other_users_group, g_list_model_get_n_items (G_LIST_MODEL (self->model)) > 1);
}

static GtkWidget *
create_user_row (gpointer item, gpointer user_data)
{
    ActUser *user;
    GtkWidget *row, *user_image;

    row = g_object_new (CC_TYPE_LIST_ROW, "show-arrow", TRUE, NULL);
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
    adw_preferences_row_set_use_underline (ADW_PREFERENCES_ROW (row), FALSE);

    user = item;
    g_object_set_data (G_OBJECT (row), "uid", GINT_TO_POINTER (act_user_get_uid (user)));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), get_real_or_user_name (user));
    user_image = adw_avatar_new (32, NULL, TRUE);
    setup_avatar_for_user (ADW_AVATAR (user_image), user);
    adw_action_row_add_prefix (ADW_ACTION_ROW (row), user_image);

    if (act_user_get_uid (user) == getuid ())
        gtk_widget_set_visible (GTK_WIDGET (row), FALSE);

    return row;
}

static gint
sort_users (gconstpointer a, gconstpointer b, gpointer user_data)
{
    ActUser *ua, *ub;
    g_autofree gchar *name1 = NULL;
    g_autofree gchar *name2 = NULL;

    ua = ACT_USER ((gpointer *) a);
    ub = ACT_USER ((gpointer *) b);

    /* Make sure the current user is shown first */
    if (act_user_get_uid (ua) == getuid ()) {
        return -G_MAXINT32;
    } else if (act_user_get_uid (ub) == getuid ()) {
        return G_MAXINT32;
    }

    name1 = g_utf8_collate_key (get_real_or_user_name (ua), -1);
    name2 = g_utf8_collate_key (get_real_or_user_name (ub), -1);

    return strcmp (name1, name2);
}

static void
on_user_changed (CcUsersPage *self, ActUser *user)
{
    CcUserPage *page;
    gboolean was_inhibited = self->inhibit_set_login_screen_settings_user;

    /* Refresh the users list */
    self->inhibit_set_login_screen_settings_user = TRUE;
    g_list_store_sort (self->model, sort_users, self);
    update_login_screen_settings_user_names (self);
    update_login_screen_settings_user (self);
    self->inhibit_set_login_screen_settings_user = was_inhibited;

    /* If the user has a page open, refresh that page */
    if (act_user_get_uid (user) == getuid ()) {
        cc_user_page_set_user (self->current_user_page, user, self->permission);
        return;
    }

    page = CC_USER_PAGE (adw_navigation_view_find_page (self->navigation, act_user_get_user_name (user)));
    if (page != NULL)
        cc_user_page_set_user (page, user, self->permission);
}

static void
on_user_added (CcUsersPage *self, ActUser *user)
{
    CcUserPage *page;
    gboolean was_inhibited = self->inhibit_set_login_screen_settings_user;

    if (act_user_is_system_account (user)) {
        return;
    }

    self->inhibit_set_login_screen_settings_user = TRUE;
    g_list_store_insert_sorted (self->model, user, sort_users, self);
    update_login_screen_settings_user (self);
    self->inhibit_set_login_screen_settings_user = was_inhibited;

    if (adw_navigation_view_get_visible_page (self->navigation) != ADW_NAVIGATION_PAGE (self))
        return;

    /* We're on the current user's page and a new user was just created. It's very likely the user
     * was just created by our own add-user dialog. So let's display the new user */

    page = cc_user_page_new ();
    cc_user_page_set_user (page, user, self->permission);
    adw_navigation_view_push (self->navigation, ADW_NAVIGATION_PAGE (page));
}

static void
on_user_removed (CcUsersPage *self, ActUser *user)
{
    AdwNavigationPage *page;
    guint position;
    gboolean was_inhibited = self->inhibit_set_login_screen_settings_user;

    self->inhibit_set_login_screen_settings_user = TRUE;
    if (g_list_store_find (self->model, user, &position))
        g_list_store_remove (self->model, position);
    update_login_screen_settings_user (self);
    self->inhibit_set_login_screen_settings_user = was_inhibited;

    page = adw_navigation_view_find_page (self->navigation, act_user_get_user_name (user));
    if (page != NULL)
        adw_navigation_view_pop_to_page (self->navigation, ADW_NAVIGATION_PAGE (self));
}

static void
users_loaded (CcUsersPage *self)
{
    g_autoptr(GSList) user_list = NULL;
    GSList *l;
    gboolean was_inhibited = self->inhibit_set_login_screen_settings_user;

    user_list = act_user_manager_list_users (self->user_manager);

    self->inhibit_set_login_screen_settings_user = TRUE;
    for (l = user_list; l; l = l->next) {
        ActUser *user = ACT_USER (l->data);

        /* Show all accounts in the UI except for "system" accounts, such
         * as "root" or "nobody". */
        if (act_user_is_system_account (user)) {
            continue;
        }

        if (act_user_get_uid (user) == getuid ()) {
            cc_user_page_set_user (self->current_user_page, user, self->permission);
        }

        g_list_store_insert_sorted (self->model, user, sort_users, self);
    }
    update_login_screen_settings_user (self);
    self->inhibit_set_login_screen_settings_user = was_inhibited;
}

static void
check_realmd_list_names_cb (GObject *object, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CcUsersPage) self = CC_USERS_PAGE (user_data);
    g_autoptr(GVariant) ret = NULL;
    g_autoptr(GVariant) names = NULL;
    GVariantIter iter;
    gchar *name;
    g_autoptr(GError) error = NULL;

    ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (object), result, &error);
    if (ret == NULL) {
        g_warning ("Unable to query dbus: %s", error->message);
        return;
    }

    names = g_variant_get_child_value (ret, 0);
    g_variant_iter_init (&iter, names);
    while (g_variant_iter_loop (&iter, "&s", &name)) {
        if (g_str_equal (name, "org.freedesktop.realmd"))
            gtk_widget_set_visible (GTK_WIDGET (self->add_enterprise_user_button_row), TRUE);
    }
}

static void
check_realmd (CcUsersPage *self)
{
    g_autoptr(GDBusConnection) connection = NULL;
    g_autoptr(GError) error = NULL;

    connection = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
    if (connection == NULL) {
        g_warning ("Unable to connect to dbus: %s", error->message);
        return;
    }

    g_dbus_connection_call (connection, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                            "ListActivatableNames", NULL, G_VARIANT_TYPE ("(as)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                            check_realmd_list_names_cb, g_object_ref (self));
}

static void
cc_users_page_dispose (GObject *object)
{
    CcUsersPage *self = CC_USERS_PAGE (object);

    g_cancellable_cancel (cc_panel_get_cancellable (CC_PANEL (self)));

    g_clear_object (&self->model);
    g_clear_object (&self->permission);
    g_clear_object (&self->gdm_login_screen_settings);

    G_OBJECT_CLASS (cc_users_page_parent_class)->dispose (object);
}

static void
cc_users_page_init (CcUsersPage *self)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GtkStringList) none_model = NULL;
    g_autoptr(GListStore) models = NULL;
    g_autoptr(GtkFlattenListModel) login_screen_model = NULL;
    const char *none_items[] = { _("None"), NULL };
    gboolean is_loaded = FALSE;

    gtk_widget_init_template (GTK_WIDGET (self));

    self->login_screen_settings_uid = GDM_LOGIN_SCREEN_SETTINGS_UID_UNKNOWN;

    self->model = g_list_store_new (ACT_TYPE_USER);
    gtk_list_box_bind_model (self->user_list, G_LIST_MODEL (self->model), (GtkListBoxCreateWidgetFunc) create_user_row,
                             self, NULL);

    self->inhibit_set_login_screen_settings_user = TRUE;
    none_model = gtk_string_list_new (none_items);
    models = g_list_store_new (G_TYPE_LIST_MODEL);
    g_list_store_append (models, none_model);
    g_list_store_append (models, self->model);
    login_screen_model = gtk_flatten_list_model_new (G_LIST_MODEL (g_steal_pointer (&models)));
    update_login_screen_settings_user_names (self);
    adw_combo_row_set_model (self->login_screen_settings_user_row, G_LIST_MODEL (login_screen_model));
    update_login_screen_settings_user (self);
    self->inhibit_set_login_screen_settings_user = FALSE;

    g_signal_connect_object (self->model, "items-changed", G_CALLBACK (on_users_model_changed), self,
                             G_CONNECT_SWAPPED);
    self->permission = (GPermission *) polkit_permission_new_sync (USER_ACCOUNTS_PERMISSION, NULL, NULL, &error);
    if (self->permission == NULL) {
        g_warning ("Cannot create '%s' permission: %s", USER_ACCOUNTS_PERMISSION, error->message);
    }

#ifndef CC_CANNOT_ADD_USERS
    g_object_bind_property (self->permission, "allowed", self->add_user_button_row, "sensitive", G_BINDING_SYNC_CREATE);
#endif
    g_signal_connect_object (self->permission, "notify::allowed",
                             G_CALLBACK (update_login_screen_settings_user_sensitivity), self, G_CONNECT_SWAPPED);

    self->user_manager = act_user_manager_get_default ();
    g_signal_connect_object (self->user_manager, "notify::is-loaded", G_CALLBACK (users_loaded), self,
                             G_CONNECT_SWAPPED);
    g_signal_connect_object (self->user_manager, "user-added", G_CALLBACK (on_user_added), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (self->user_manager, "user-removed", G_CALLBACK (on_user_removed), self, G_CONNECT_SWAPPED);
    g_signal_connect_object (self->user_manager, "user-changed", G_CALLBACK (on_user_changed), self, G_CONNECT_SWAPPED);

    g_object_get (self->user_manager, "is-loaded", &is_loaded, NULL);
    if (is_loaded) {
        users_loaded (self);
    }

    check_realmd (self);

    gdm_login_screen_settings_proxy_new_for_bus (
        G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, GDM_LOGIN_SCREEN_SETTINGS_DBUS_NAME,
        GDM_LOGIN_SCREEN_SETTINGS_DBUS_PATH, cc_panel_get_cancellable (CC_PANEL (self)),
        on_gdm_login_screen_settings_ready_cb, g_object_ref (self));
}

static void
cc_users_page_class_init (CcUsersPageClass *klass)
{
    GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->dispose = cc_users_page_dispose;

    g_type_ensure (CC_TYPE_LIST_ROW);
    g_type_ensure (CC_TYPE_USER_PAGE);

    gtk_widget_class_set_template_from_resource (widget_class,
                                                 "/org/gnome/control-center/system/users/cc-users-page.ui");

    widget_class->map = cc_users_page_map;

    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, add_enterprise_user_button_row);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, add_user_button_row);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, current_user_page);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, other_users_group);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, user_list);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, login_screen);
    gtk_widget_class_bind_template_child (widget_class, CcUsersPage, login_screen_settings_user_row);

    gtk_widget_class_bind_template_callback (widget_class, add_user);
    gtk_widget_class_bind_template_callback (widget_class, add_enterprise_user);
    gtk_widget_class_bind_template_callback (widget_class, on_user_row_activated);
    gtk_widget_class_bind_template_callback (widget_class, on_login_screen_settings_user_selected);
}
