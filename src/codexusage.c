#include <gtk/gtk.h>
#include <json-glib/json-glib.h>
#include <libxfce4panel/libxfce4panel.h>
#include <libxfce4util/libxfce4util.h>
#include <libxfce4ui/libxfce4ui.h>
#include <libsoup/soup.h>

#define DEFAULT_BASE_URL "https://chatgpt.com/backend-api"
#define DEFAULT_REFRESH_SECONDS 300
#define CREDIT_REFRESH_SECONDS 86400

typedef struct {
    gdouble used_percent;
    gint64 reset_at;
    gint64 window_seconds;
    gboolean present;
} LimitWindow;

typedef struct {
    gchar *error;
    LimitWindow five_hour;
    LimitWindow weekly;
    guint available_count;
    GPtrArray *credit_expiries;
    gboolean credits_updated;
} UsageSnapshot;

typedef struct {
    gint ref_count;
    XfcePanelPlugin *plugin;
    GtkWidget *box;
    GtkWidget *five_label;
    GtkWidget *five_bar;
    GtkWidget *weekly_label;
    GtkWidget *weekly_bar;
    gchar *auth_file;
    gchar *manual_token;
    gchar *base_url;
    guint refresh_seconds;
    guint refresh_source;
    guint available_count;
    GPtrArray *credit_expiries;
    gint64 last_credit_fetch;
    gboolean credits_loaded;
    gboolean disposed;
} CodexUsagePlugin;

static void codex_usage_save(CodexUsagePlugin *self);
static void codex_usage_refresh(CodexUsagePlugin *self);

static CodexUsagePlugin *codex_usage_ref(CodexUsagePlugin *self)
{
    g_atomic_int_inc(&self->ref_count);
    return self;
}

static void codex_usage_unref(CodexUsagePlugin *self)
{
    if (!g_atomic_int_dec_and_test(&self->ref_count)) {
        return;
    }

    g_free(self->auth_file);
    g_free(self->manual_token);
    g_free(self->base_url);
    g_clear_pointer(&self->credit_expiries, g_ptr_array_unref);
    g_free(self);
}

static UsageSnapshot *usage_snapshot_new(void)
{
    UsageSnapshot *snapshot = g_new0(UsageSnapshot, 1);
    snapshot->credit_expiries = g_ptr_array_new_with_free_func(g_free);
    return snapshot;
}

static void usage_snapshot_free(UsageSnapshot *snapshot)
{
    if (snapshot == NULL) {
        return;
    }
    g_clear_pointer(&snapshot->error, g_free);
    g_clear_pointer(&snapshot->credit_expiries, g_ptr_array_unref);
    g_free(snapshot);
}

static gchar *expand_home(const gchar *path)
{
    if (path == NULL || path[0] == '\0') {
        return g_build_filename(g_get_home_dir(), ".codex", "auth.json", NULL);
    }
    if (g_str_has_prefix(path, "~/")) {
        return g_build_filename(g_get_home_dir(), path + 2, NULL);
    }
    return g_strdup(path);
}

static gchar *read_access_token(const gchar *auth_file, const gchar *manual_token, GError **error)
{
    if (manual_token != NULL && manual_token[0] != '\0') {
        return g_strdup(manual_token);
    }

    g_autofree gchar *expanded = expand_home(auth_file);
    g_autofree gchar *contents = NULL;
    if (!g_file_get_contents(expanded, &contents, NULL, error)) {
        return NULL;
    }

    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, contents, -1, error)) {
        return NULL;
    }

    JsonNode *root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Auth file root is not an object");
        return NULL;
    }

    JsonObject *object = json_node_get_object(root);
    JsonObject *tokens = json_object_has_member(object, "tokens") ? json_object_get_object_member(object, "tokens") : NULL;
    const gchar *token = tokens != NULL && json_object_has_member(tokens, "access_token") ? json_object_get_string_member(tokens, "access_token") : NULL;
    if (token == NULL || token[0] == '\0') {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "No tokens.access_token in auth file");
        return NULL;
    }

    return g_strdup(token);
}

static gdouble json_double_or(JsonObject *object, const gchar *name, gdouble fallback)
{
    return json_object_has_member(object, name) ? json_object_get_double_member(object, name) : fallback;
}

static gint64 json_int_or(JsonObject *object, const gchar *name, gint64 fallback)
{
    return json_object_has_member(object, name) ? json_object_get_int_member(object, name) : fallback;
}

static const gchar *json_string_or(JsonObject *object, const gchar *name, const gchar *fallback)
{
    return json_object_has_member(object, name) ? json_object_get_string_member(object, name) : fallback;
}

static gchar *join_url(const gchar *base_url, const gchar *path)
{
    g_autofree gchar *trimmed = g_strdup(base_url == NULL || base_url[0] == '\0' ? DEFAULT_BASE_URL : base_url);
    while (g_str_has_suffix(trimmed, "/")) {
        trimmed[strlen(trimmed) - 1] = '\0';
    }
    return g_strconcat(trimmed, path, NULL);
}

static gchar *http_get_json(const gchar *url, const gchar *token, GError **error)
{
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) message = soup_message_new("GET", url);
    if (message == NULL) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid URL: %s", url);
        return NULL;
    }

    g_autofree gchar *auth = g_strdup_printf("Bearer %s", token);
    soup_message_headers_append(soup_message_get_request_headers(message), "Authorization", auth);
    soup_message_headers_append(soup_message_get_request_headers(message), "Accept", "application/json");

    g_autoptr(GBytes) bytes = soup_session_send_and_read(session, message, NULL, error);
    if (bytes == NULL) {
        return NULL;
    }

    guint status = soup_message_get_status(message);
    if (status < 200 || status >= 300) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "HTTP %u from %s", status, url);
        return NULL;
    }

    gsize size = 0;
    const gchar *data = g_bytes_get_data(bytes, &size);
    return g_strndup(data, size);
}

static void parse_window(JsonObject *rate_limit, const gchar *name, LimitWindow *window)
{
    JsonObject *object = json_object_has_member(rate_limit, name) ? json_object_get_object_member(rate_limit, name) : NULL;
    if (object == NULL) {
        return;
    }

    window->used_percent = json_double_or(object, "used_percent", 0.0);
    window->reset_at = json_int_or(object, "reset_at", 0);
    window->window_seconds = json_int_or(object, "limit_window_seconds", 0);
    window->present = TRUE;
}

static gboolean parse_usage(const gchar *json, UsageSnapshot *snapshot, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, json, -1, error)) {
        return FALSE;
    }

    JsonNode *root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Usage response root is not an object");
        return FALSE;
    }

    JsonObject *object = json_node_get_object(root);
    JsonObject *rate_limit = json_object_has_member(object, "rate_limit") ? json_object_get_object_member(object, "rate_limit") : NULL;
    if (rate_limit != NULL) {
        parse_window(rate_limit, "primary_window", &snapshot->five_hour);
        parse_window(rate_limit, "secondary_window", &snapshot->weekly);
    }

    JsonObject *credits = json_object_has_member(object, "rate_limit_reset_credits") ? json_object_get_object_member(object, "rate_limit_reset_credits") : NULL;
    if (credits != NULL) {
        snapshot->available_count = json_int_or(credits, "available_count", 0);
    }

    return TRUE;
}

static gboolean parse_reset_credits(const gchar *json, UsageSnapshot *snapshot, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, json, -1, error)) {
        return FALSE;
    }

    JsonNode *root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Credits response root is not an object");
        return FALSE;
    }

    JsonObject *object = json_node_get_object(root);
    snapshot->available_count = json_int_or(object, "available_count", snapshot->available_count);
    JsonArray *credits = json_object_has_member(object, "credits") ? json_object_get_array_member(object, "credits") : NULL;
    if (credits == NULL) {
        snapshot->credits_updated = TRUE;
        return TRUE;
    }

    guint count = json_array_get_length(credits);
    for (guint index = 0; index < count; index++) {
        JsonObject *credit = json_array_get_object_element(credits, index);
        if (credit == NULL) {
            continue;
        }
        const gchar *status = json_string_or(credit, "status", "");
        const gchar *expires_at = json_string_or(credit, "expires_at", "");
        if (g_strcmp0(status, "available") == 0 && expires_at[0] != '\0') {
            g_ptr_array_add(snapshot->credit_expiries, g_strdup(expires_at));
        }
    }

    snapshot->credits_updated = TRUE;
    return TRUE;
}

static gchar *format_reset_time(gint64 unix_time)
{
    if (unix_time <= 0) {
        return g_strdup("reset unknown");
    }

    g_autoptr(GDateTime) reset = g_date_time_new_from_unix_local(unix_time);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    gint64 seconds = g_date_time_difference(reset, now) / G_TIME_SPAN_SECOND;
    if (seconds < 0) {
        return g_strdup("now");
    }
    if (seconds < 3600) {
        return g_strdup_printf("%ldm", (long)((seconds + 59) / 60));
    }
    if (seconds < 86400) {
        return g_strdup_printf("%ldh%ldm", (long)(seconds / 3600), (long)((seconds % 3600) / 60));
    }
    return g_strdup_printf("%ldd", (long)((seconds + 86399) / 86400));
}

static gchar *format_expiry(const gchar *iso_time)
{
    g_autoptr(GDateTime) parsed = g_date_time_new_from_iso8601(iso_time, NULL);
    if (parsed == NULL) {
        return g_strdup("expires ?");
    }

    g_autoptr(GDateTime) local = g_date_time_to_local(parsed);
    return g_date_time_format(local, "%b %-d");
}

static void set_window(GtkWidget *label, GtkWidget *bar, const gchar *name, const LimitWindow *window)
{
    if (!window->present) {
        gtk_label_set_text(GTK_LABEL(label), name);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), 0.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), "No data");
        return;
    }

    gdouble remaining_percent = CLAMP(100.0 - window->used_percent, 0.0, 100.0);
    gdouble fraction = remaining_percent / 100.0;
    g_autofree gchar *reset = format_reset_time(window->reset_at);
    g_autofree gchar *bar_text = g_strdup_printf("%.0f%% left %s", remaining_percent, reset);
    gtk_label_set_text(GTK_LABEL(label), name);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), fraction);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), bar_text);
}

static void codex_usage_apply_snapshot(CodexUsagePlugin *self, UsageSnapshot *snapshot)
{
    if (self->disposed) {
        return;
    }

    if (snapshot->error != NULL) {
        gtk_widget_set_tooltip_text(self->box, snapshot->error);
        return;
    }

    set_window(self->five_label, self->five_bar, "5h", &snapshot->five_hour);
    set_window(self->weekly_label, self->weekly_bar, "Weekly", &snapshot->weekly);

    if (snapshot->credits_updated) {
        g_ptr_array_set_size(self->credit_expiries, 0);
        for (guint index = 0; index < snapshot->credit_expiries->len; index++) {
            const gchar *expiry = g_ptr_array_index(snapshot->credit_expiries, index);
            g_ptr_array_add(self->credit_expiries, g_strdup(expiry));
        }
        self->available_count = snapshot->available_count;
        self->last_credit_fetch = g_get_real_time() / G_USEC_PER_SEC;
        self->credits_loaded = TRUE;
        codex_usage_save(self);
    }

    g_autoptr(GString) tooltip = g_string_new(NULL);
    if (!self->credits_loaded) {
        g_string_append(tooltip, "Banked resets: loading");
    } else if (self->credit_expiries->len == 0 && self->available_count == 0) {
        g_string_append(tooltip, "Banked resets: 0");
    } else if (self->credit_expiries->len == 0) {
        g_string_append_printf(tooltip, "Banked resets: %u", self->available_count);
    } else {
        g_string_append_printf(tooltip, "Banked resets: %u", self->credit_expiries->len);
        for (guint index = 0; index < self->credit_expiries->len; index++) {
            const gchar *expiry = g_ptr_array_index(self->credit_expiries, index);
            g_autofree gchar *date = format_expiry(expiry);
            g_string_append_printf(tooltip, "\nReset %u expires %s", index + 1, date);
        }
    }

    gtk_widget_set_tooltip_text(self->box, tooltip->str);
    gtk_widget_show_all(self->box);
}

typedef struct {
    gchar *auth_file;
    gchar *manual_token;
    gchar *base_url;
    gboolean fetch_credits;
} FetchRequest;

static void fetch_request_free(FetchRequest *request)
{
    g_free(request->auth_file);
    g_free(request->manual_token);
    g_free(request->base_url);
    g_free(request);
}

static void fetch_usage_task(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
    FetchRequest *request = task_data;
    g_autoptr(GError) error = NULL;
    UsageSnapshot *snapshot = usage_snapshot_new();

    g_autofree gchar *token = read_access_token(request->auth_file, request->manual_token, &error);
    if (token == NULL) {
        snapshot->error = g_strdup(error->message);
        g_task_return_pointer(task, snapshot, (GDestroyNotify)usage_snapshot_free);
        return;
    }

    g_autofree gchar *usage_url = join_url(request->base_url, "/wham/usage");
    g_autofree gchar *usage_json = http_get_json(usage_url, token, &error);
    if (usage_json == NULL || !parse_usage(usage_json, snapshot, &error)) {
        snapshot->error = g_strdup(error->message);
        g_task_return_pointer(task, snapshot, (GDestroyNotify)usage_snapshot_free);
        return;
    }

    if (request->fetch_credits) {
        g_autofree gchar *credits_url = join_url(request->base_url, "/wham/rate-limit-reset-credits");
        g_autofree gchar *credits_json = http_get_json(credits_url, token, &error);
        if (credits_json == NULL || !parse_reset_credits(credits_json, snapshot, &error)) {
            g_clear_error(&error);
        }
    }

    g_task_return_pointer(task, snapshot, (GDestroyNotify)usage_snapshot_free);
}

static void fetch_usage_done(GObject *source_object, GAsyncResult *result, gpointer user_data)
{
    CodexUsagePlugin *self = user_data;
    GTask *task = G_TASK(result);
    UsageSnapshot *snapshot = g_task_propagate_pointer(task, NULL);
    codex_usage_apply_snapshot(self, snapshot);
    usage_snapshot_free(snapshot);
    codex_usage_unref(self);
}

static gboolean refresh_timeout(gpointer user_data)
{
    codex_usage_refresh(user_data);
    return G_SOURCE_CONTINUE;
}

static void codex_usage_refresh(CodexUsagePlugin *self)
{
    FetchRequest *request = g_new0(FetchRequest, 1);
    request->auth_file = g_strdup(self->auth_file);
    request->manual_token = g_strdup(self->manual_token);
    request->base_url = g_strdup(self->base_url);
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    request->fetch_credits = !self->credits_loaded || now - self->last_credit_fetch >= CREDIT_REFRESH_SECONDS;

    g_autoptr(GTask) task = g_task_new(NULL, NULL, fetch_usage_done, codex_usage_ref(self));
    g_task_set_task_data(task, request, (GDestroyNotify)fetch_request_free);
    g_task_run_in_thread(task, fetch_usage_task);
}

static void codex_usage_schedule(CodexUsagePlugin *self)
{
    if (self->refresh_source != 0) {
        g_source_remove(self->refresh_source);
    }
    self->refresh_source = g_timeout_add_seconds(MAX(self->refresh_seconds, 30), refresh_timeout, self);
}

static void codex_usage_load(CodexUsagePlugin *self)
{
    gchar *file = xfce_panel_plugin_save_location(self->plugin, TRUE);
    if (file == NULL) {
        return;
    }

    XfceRc *rc = xfce_rc_simple_open(file, TRUE);
    g_free(file);
    if (rc == NULL) {
        return;
    }

    g_free(self->auth_file);
    g_free(self->manual_token);
    g_free(self->base_url);
    self->auth_file = g_strdup(xfce_rc_read_entry(rc, "auth_file", "~/.codex/auth.json"));
    self->manual_token = g_strdup(xfce_rc_read_entry(rc, "manual_token", ""));
    self->base_url = g_strdup(xfce_rc_read_entry(rc, "base_url", DEFAULT_BASE_URL));
    self->refresh_seconds = xfce_rc_read_int_entry(rc, "refresh_seconds", DEFAULT_REFRESH_SECONDS);
    self->available_count = xfce_rc_read_int_entry(rc, "available_count", 0);
    const gchar *last_credit_fetch = xfce_rc_read_entry(rc, "last_credit_fetch", "0");
    self->last_credit_fetch = g_ascii_strtoll(last_credit_fetch, NULL, 10);
    const gchar *cached_expiries = xfce_rc_read_entry(rc, "credit_expiries", "");
    if (cached_expiries[0] != '\0') {
        g_auto(GStrv) expiries = g_strsplit(cached_expiries, ",", -1);
        for (gchar **expiry = expiries; *expiry != NULL; expiry++) {
            if ((*expiry)[0] != '\0') {
                g_ptr_array_add(self->credit_expiries, g_strdup(*expiry));
            }
        }
    }
    self->credits_loaded = self->last_credit_fetch > 0;
    xfce_rc_close(rc);
}

static void codex_usage_save(CodexUsagePlugin *self)
{
    gchar *file = xfce_panel_plugin_save_location(self->plugin, TRUE);
    if (file == NULL) {
        return;
    }

    XfceRc *rc = xfce_rc_simple_open(file, FALSE);
    g_free(file);
    if (rc == NULL) {
        return;
    }

    xfce_rc_write_entry(rc, "auth_file", self->auth_file);
    xfce_rc_write_entry(rc, "manual_token", self->manual_token);
    xfce_rc_write_entry(rc, "base_url", self->base_url);
    xfce_rc_write_int_entry(rc, "refresh_seconds", self->refresh_seconds);
    xfce_rc_write_int_entry(rc, "available_count", self->available_count);
    g_autofree gchar *last_credit_fetch = g_strdup_printf("%" G_GINT64_FORMAT, self->last_credit_fetch);
    xfce_rc_write_entry(rc, "last_credit_fetch", last_credit_fetch);
    g_autoptr(GString) expiries = g_string_new(NULL);
    for (guint index = 0; index < self->credit_expiries->len; index++) {
        if (index > 0) {
            g_string_append_c(expiries, ',');
        }
        g_string_append(expiries, g_ptr_array_index(self->credit_expiries, index));
    }
    xfce_rc_write_entry(rc, "credit_expiries", expiries->str);
    xfce_rc_close(rc);
}

static void properties_response(GtkDialog *dialog, gint response_id, gpointer user_data)
{
    CodexUsagePlugin *self = user_data;
    if (response_id == GTK_RESPONSE_APPLY || response_id == GTK_RESPONSE_OK) {
        GtkWidget *auth_entry = g_object_get_data(G_OBJECT(dialog), "auth-entry");
        GtkWidget *token_entry = g_object_get_data(G_OBJECT(dialog), "token-entry");
        GtkWidget *base_entry = g_object_get_data(G_OBJECT(dialog), "base-entry");
        GtkWidget *refresh_spin = g_object_get_data(G_OBJECT(dialog), "refresh-spin");
        const gchar *auth_file = gtk_entry_get_text(GTK_ENTRY(auth_entry));
        const gchar *manual_token = gtk_entry_get_text(GTK_ENTRY(token_entry));
        const gchar *base_url = gtk_entry_get_text(GTK_ENTRY(base_entry));
        gboolean auth_changed = g_strcmp0(self->auth_file, auth_file) != 0
            || g_strcmp0(self->manual_token, manual_token) != 0
            || g_strcmp0(self->base_url, base_url) != 0;

        g_free(self->auth_file);
        g_free(self->manual_token);
        g_free(self->base_url);
        self->auth_file = g_strdup(auth_file);
        self->manual_token = g_strdup(manual_token);
        self->base_url = g_strdup(base_url);
        self->refresh_seconds = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(refresh_spin));
        if (auth_changed) {
            self->available_count = 0;
            g_ptr_array_set_size(self->credit_expiries, 0);
            self->last_credit_fetch = 0;
            self->credits_loaded = FALSE;
        }
        codex_usage_save(self);
        codex_usage_schedule(self);
        codex_usage_refresh(self);
    }

    if (response_id == GTK_RESPONSE_OK || response_id == GTK_RESPONSE_CLOSE || response_id == GTK_RESPONSE_DELETE_EVENT) {
        gtk_widget_destroy(GTK_WIDGET(dialog));
    }
}

static void codex_usage_properties(XfcePanelPlugin *plugin, CodexUsagePlugin *self)
{
    GtkWidget *dialog = xfce_titled_dialog_new_with_buttons(
        "Codex Usage Properties",
        GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(plugin))),
        GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Close",
        GTK_RESPONSE_CLOSE,
        "_Apply",
        GTK_RESPONSE_APPLY,
        "_OK",
        GTK_RESPONSE_OK,
        NULL
    );

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 12);
    gtk_container_add(GTK_CONTAINER(content), grid);

    GtkWidget *auth_label = gtk_label_new("Auth file");
    GtkWidget *auth_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(auth_entry), self->auth_file);

    GtkWidget *token_label = gtk_label_new("Bearer token override");
    GtkWidget *token_entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(token_entry), FALSE);
    gtk_entry_set_text(GTK_ENTRY(token_entry), self->manual_token);

    GtkWidget *base_label = gtk_label_new("Base URL");
    GtkWidget *base_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(base_entry), self->base_url);

    GtkWidget *refresh_label = gtk_label_new("Refresh seconds");
    GtkWidget *refresh_spin = gtk_spin_button_new_with_range(30, 3600, 30);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(refresh_spin), self->refresh_seconds);

    gtk_widget_set_halign(auth_label, GTK_ALIGN_END);
    gtk_widget_set_halign(token_label, GTK_ALIGN_END);
    gtk_widget_set_halign(base_label, GTK_ALIGN_END);
    gtk_widget_set_halign(refresh_label, GTK_ALIGN_END);

    gtk_grid_attach(GTK_GRID(grid), auth_label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), auth_entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), token_label, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), token_entry, 1, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), base_label, 0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), base_entry, 1, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), refresh_label, 0, 3, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), refresh_spin, 1, 3, 1, 1);

    g_object_set_data(G_OBJECT(dialog), "auth-entry", auth_entry);
    g_object_set_data(G_OBJECT(dialog), "token-entry", token_entry);
    g_object_set_data(G_OBJECT(dialog), "base-entry", base_entry);
    g_object_set_data(G_OBJECT(dialog), "refresh-spin", refresh_spin);
    g_signal_connect(dialog, "response", G_CALLBACK(properties_response), self);
    gtk_widget_show_all(dialog);
}

static void codex_usage_free(XfcePanelPlugin *plugin, CodexUsagePlugin *self)
{
    self->disposed = TRUE;
    if (self->refresh_source != 0) {
        g_source_remove(self->refresh_source);
    }
    codex_usage_unref(self);
}

static void codex_usage_construct(XfcePanelPlugin *plugin)
{
    CodexUsagePlugin *self = g_new0(CodexUsagePlugin, 1);
    self->ref_count = 1;
    self->plugin = plugin;
    self->auth_file = g_strdup("~/.codex/auth.json");
    self->manual_token = g_strdup("");
    self->base_url = g_strdup(DEFAULT_BASE_URL);
    self->refresh_seconds = DEFAULT_REFRESH_SECONDS;
    self->credit_expiries = g_ptr_array_new_with_free_func(g_free);

    self->box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(self->box), 3);
    self->five_label = gtk_label_new("5h");
    self->five_bar = gtk_progress_bar_new();
    self->weekly_label = gtk_label_new("Weekly");
    self->weekly_bar = gtk_progress_bar_new();

    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(self->five_bar), TRUE);
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(self->weekly_bar), TRUE);
    gtk_widget_set_size_request(self->five_bar, 120, 16);
    gtk_widget_set_size_request(self->weekly_bar, 120, 16);
    gtk_label_set_xalign(GTK_LABEL(self->five_label), 0.0);
    gtk_label_set_xalign(GTK_LABEL(self->weekly_label), 0.0);
    gtk_widget_set_tooltip_text(self->box, "Loading");

    GtkWidget *five_group = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    GtkWidget *weekly_group = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_box_pack_start(GTK_BOX(five_group), self->five_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(five_group), self->five_bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(weekly_group), self->weekly_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(weekly_group), self->weekly_bar, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(self->box), five_group, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(self->box), weekly_group, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(plugin), self->box);

    xfce_panel_plugin_menu_show_configure(plugin);
    g_signal_connect(plugin, "configure-plugin", G_CALLBACK(codex_usage_properties), self);
    g_signal_connect(plugin, "free-data", G_CALLBACK(codex_usage_free), self);

    codex_usage_load(self);
    codex_usage_schedule(self);
    codex_usage_refresh(self);
    gtk_widget_show_all(GTK_WIDGET(plugin));
}

XFCE_PANEL_PLUGIN_REGISTER(codex_usage_construct)
