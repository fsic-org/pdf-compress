#include "window.h"
#include "compressor.h"

static const char *const DEFAULT_HINT =
    "Перетащите PDF-файлы в окно или нажмите «Добавить PDF…»";

enum {
    COL_PATH = 0,
    COL_DISPLAY_NAME,
    COL_INPUT_SIZE_STR,
    COL_OUTPUT_SIZE_STR,
    COL_STATUS,
    COL_ERROR_DETAIL,
    NUM_COLS
};

typedef struct {
    GtkWidget *window;
    GtkWidget *info_bar;
    GtkWidget *info_label;

    GtkListStore *store;    /* owned by tree_view */
    GtkWidget *tree_view;

    GtkWidget *btn_add;
    GtkWidget *btn_remove;
    GtkWidget *btn_clear;

    GtkWidget *radio_same_dir;
    GtkWidget *radio_custom_dir;
    GtkWidget *dir_chooser;

    GtkWidget *combo_preset;
    GtkWidget *custom_box;
    GtkWidget *spin_dpi;
    GtkWidget *spin_quality;

    GtkWidget *combo_compat;
    GtkWidget *check_grayscale;
    GtkWidget *check_dedup;
    GtkWidget *check_keep_orig;

    GtkWidget *progress_bar;
    GtkWidget *summary_label;
    GtkWidget *btn_run;
    GtkWidget *btn_cancel;

    char *gs_path;

    /* Active batch state */
    bool running;
    bool cancel_requested;
    PdfCompressor *active_job;
    guint pulse_timer_id;

    int total_jobs;
    int current_index;
    int succeeded_jobs;
    int failed_jobs;
    int64_t total_in_bytes;
    int64_t total_out_bytes;
} AppWindow;

static void update_controls_sensitivity(AppWindow *aw) {
    GtkTreeIter iter;
    bool has_files = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(aw->store), &iter);
    bool has_gs = (aw->gs_path != NULL);
    bool idle = !aw->running;

    GtkWidget *editable[] = {
        aw->btn_add, aw->radio_same_dir, aw->radio_custom_dir,
        aw->combo_preset, aw->spin_dpi, aw->spin_quality,
        aw->combo_compat, aw->check_grayscale, aw->check_dedup, aw->check_keep_orig
    };
    for (gsize i = 0; i < G_N_ELEMENTS(editable); i++) {
        gtk_widget_set_sensitive(editable[i], idle);
    }

    bool use_custom_dir = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->radio_custom_dir));
    gtk_widget_set_sensitive(aw->dir_chooser, idle && use_custom_dir);
    gtk_widget_set_sensitive(aw->btn_remove, idle && has_files);
    gtk_widget_set_sensitive(aw->btn_clear, idle && has_files);

    gtk_widget_set_sensitive(aw->btn_run, idle && has_files && has_gs);
    gtk_widget_set_sensitive(aw->btn_cancel, aw->running);
    gtk_widget_set_visible(aw->btn_cancel, aw->running);
}

static void check_ghostscript(AppWindow *aw) {
    g_free(aw->gs_path);
    aw->gs_path = pdf_compressor_find_gs();

    if (aw->gs_path) {
        gtk_widget_hide(aw->info_bar);
    } else {
#ifdef __APPLE__
        const char *hint = "Ghostscript (gs) не найден. Установите его командой: brew install ghostscript";
#elif defined(G_OS_WIN32)
        const char *hint = "Ghostscript (gswin64c) не найден. Установите Ghostscript с ghostscript.com и добавьте в PATH.";
#else
        const char *hint = "Ghostscript (gs) не найден. Установите пакет ghostscript (например: sudo apt install ghostscript).";
#endif
        gtk_label_set_text(GTK_LABEL(aw->info_label), hint);
        gtk_widget_show_all(aw->info_bar);
    }
    update_controls_sensitivity(aw);
}

static bool store_contains_path(AppWindow *aw, const char *path) {
    GtkTreeIter iter;
    GtkTreeModel *model = GTK_TREE_MODEL(aw->store);
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
         valid;
         valid = gtk_tree_model_iter_next(model, &iter))
    {
        char *existing = NULL;
        gtk_tree_model_get(model, &iter, COL_PATH, &existing, -1);
        bool match = (g_strcmp0(existing, path) == 0);
        g_free(existing);
        if (match) return true;
    }
    return false;
}

static void add_single_pdf(AppWindow *aw, const char *raw_path) {
    if (!raw_path || !*raw_path) return;

    /* Canonicalize to an absolute path so relative & absolute paths deduplicate cleanly */
    GFile *f = g_file_new_for_path(raw_path);
    char *path = g_file_get_path(f);
    if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR) || store_contains_path(aw, path)) {
        g_free(path);
        g_object_unref(f);
        return;
    }

    GFileInfo *info = g_file_query_info(
        f, G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, NULL, NULL);
    int64_t bytes = info ? (int64_t)g_file_info_get_size(info) : -1;
    g_clear_object(&info);
    g_object_unref(f);

    char *base = g_path_get_basename(path);
    char *size_str = pdf_format_size(bytes);

    GtkTreeIter iter;
    gtk_list_store_append(aw->store, &iter);
    gtk_list_store_set(aw->store, &iter,
                       COL_PATH, path,
                       COL_DISPLAY_NAME, base,
                       COL_INPUT_SIZE_STR, size_str,
                       COL_OUTPUT_SIZE_STR, "—",
                       COL_STATUS, "Ожидает",
                       COL_ERROR_DETAIL, "",
                       -1);

    g_free(path);
    g_free(base);
    g_free(size_str);
}

void pdf_window_add_path(GtkWidget *window, const char *path) {
    AppWindow *aw = (AppWindow *)g_object_get_data(G_OBJECT(window), "app-window");
    if (!aw || !path || aw->running) return;

    if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
        GDir *dir = g_dir_open(path, 0, NULL);
        if (dir) {
            const char *name = NULL;
            while ((name = g_dir_read_name(dir)) != NULL) {
                char *lower = g_ascii_strdown(name, -1);
                bool is_pdf = g_str_has_suffix(lower, ".pdf");
                g_free(lower);
                if (is_pdf) {
                    char *full = g_build_filename(path, name, NULL);
                    add_single_pdf(aw, full);
                    g_free(full);
                }
            }
            g_dir_close(dir);
        }
    } else {
        add_single_pdf(aw, path);
    }

    update_controls_sensitivity(aw);
}

static void stop_pulse_timer(AppWindow *aw) {
    if (aw->pulse_timer_id != 0) {
        g_source_remove(aw->pulse_timer_id);
        aw->pulse_timer_id = 0;
    }
}

static gboolean on_pulse_tick(gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    if (!aw->running) {
        aw->pulse_timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    gtk_progress_bar_pulse(GTK_PROGRESS_BAR(aw->progress_bar));
    return G_SOURCE_CONTINUE;
}

static bool get_iter_at_index(GtkListStore *store, int index, GtkTreeIter *iter) {
    return gtk_tree_model_iter_nth_child(GTK_TREE_MODEL(store), iter, NULL, index) == TRUE;
}

static PdfCompressOptions collect_options(AppWindow *aw) {
    const char *compat = gtk_combo_box_get_active_id(GTK_COMBO_BOX(aw->combo_compat));
    PdfCompressOptions opts = {
        .preset = PDF_PRESET_EBOOK,
        .custom_dpi = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(aw->spin_dpi)),
        .jpeg_quality = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(aw->spin_quality)),
        .compat_level = compat ? compat : "1.5",
        .grayscale = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->check_grayscale)),
        .deduplicate_images = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->check_dedup)),
        .keep_original_if_larger = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->check_keep_orig)),
    };

    const char *id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(aw->combo_preset));
    if (g_strcmp0(id, "screen") == 0)        opts.preset = PDF_PRESET_SCREEN;
    else if (g_strcmp0(id, "ebook") == 0)    opts.preset = PDF_PRESET_EBOOK;
    else if (g_strcmp0(id, "printer") == 0)  opts.preset = PDF_PRESET_PRINTER;
    else if (g_strcmp0(id, "prepress") == 0) opts.preset = PDF_PRESET_PREPRESS;
    else if (g_strcmp0(id, "custom") == 0)   opts.preset = PDF_PRESET_CUSTOM;
    return opts;
}

static void start_next_job(AppWindow *aw);

static void finish_batch(AppWindow *aw) {
    stop_pulse_timer(aw);
    aw->running = false;

    if (aw->active_job) {
        pdf_compressor_free(aw->active_job);
        aw->active_job = NULL;
    }

    if (aw->cancel_requested) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(aw->progress_bar), 0.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(aw->progress_bar), "Отменено");
        gtk_label_set_text(GTK_LABEL(aw->summary_label), "Сжатие отменено пользователем");
    } else {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(aw->progress_bar), 1.0);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(aw->progress_bar), "Готово");

        char *in_s = pdf_format_size(aw->total_in_bytes);
        char *out_s = pdf_format_size(aw->total_out_bytes);
        double pct = (aw->total_in_bytes > 0)
                         ? (1.0 - (double)aw->total_out_bytes / (double)aw->total_in_bytes) * 100.0
                         : 0.0;

        char *summary = (aw->failed_jobs == 0)
            ? g_strdup_printf("Готово: %d из %d  •  %s → %s (экономия %.1f%%)",
                              aw->succeeded_jobs, aw->total_jobs, in_s, out_s, pct)
            : g_strdup_printf("Завершено: успешно %d, ошибок %d  •  %s → %s (экономия %.1f%%)",
                              aw->succeeded_jobs, aw->failed_jobs, in_s, out_s, pct);

        gtk_label_set_text(GTK_LABEL(aw->summary_label), summary);
        g_free(summary);
        g_free(in_s);
        g_free(out_s);
    }

    update_controls_sensitivity(aw);
}

static void on_job_progress(int current_page, int total_pages, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    if (!aw->running || aw->cancel_requested || total_pages <= 0) return;

    stop_pulse_timer(aw);
    double file_frac = CLAMP((double)current_page / (double)total_pages, 0.0, 1.0);
    double overall = ((double)aw->current_index + file_frac) / (double)MAX(aw->total_jobs, 1);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(aw->progress_bar), overall);

    char *bar_text = g_strdup_printf("Файл %d из %d — стр. %d / %d",
                                     aw->current_index + 1, aw->total_jobs,
                                     current_page, total_pages);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(aw->progress_bar), bar_text);
    g_free(bar_text);

    GtkTreeIter iter;
    if (get_iter_at_index(aw->store, aw->current_index, &iter)) {
        char *status = g_strdup_printf("Сжатие (%d / %d)…", current_page, total_pages);
        gtk_list_store_set(aw->store, &iter, COL_STATUS, status, -1);
        g_free(status);
    }
}

static void on_job_done(const PdfCompressResult *result, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    stop_pulse_timer(aw);

    GtkTreeIter iter;
    if (get_iter_at_index(aw->store, aw->current_index, &iter)) {
        if (result->cancelled || aw->cancel_requested) {
            gtk_list_store_set(aw->store, &iter,
                               COL_STATUS, "Отменено",
                               COL_ERROR_DETAIL, "",
                               -1);
        } else if (result->success) {
            aw->succeeded_jobs++;
            if (result->input_size > 0)  aw->total_in_bytes += result->input_size;
            if (result->output_size > 0) aw->total_out_bytes += result->output_size;

            char *out_s = pdf_format_size(result->output_size);
            char *out_col = (result->input_size > 0 && result->output_size >= 0)
                ? g_strdup_printf("%s (%+.1f%%)", out_s,
                                  ((double)result->output_size / (double)result->input_size - 1.0) * 100.0)
                : g_strdup(out_s);

            gtk_list_store_set(aw->store, &iter,
                               COL_OUTPUT_SIZE_STR, out_col,
                               COL_STATUS, result->kept_original ? "Оставлен оригинал" : "Готово",
                               COL_ERROR_DETAIL, "",
                               -1);
            g_free(out_s);
            g_free(out_col);
        } else {
            aw->failed_jobs++;
            gtk_list_store_set(aw->store, &iter,
                               COL_OUTPUT_SIZE_STR, "—",
                               COL_STATUS, "Ошибка (дважды кликните)",
                               COL_ERROR_DETAIL, result->error_message ? result->error_message : "Неизвестная ошибка",
                               -1);
        }
    }

    if (aw->active_job) {
        pdf_compressor_free(aw->active_job);
        aw->active_job = NULL;
    }

    if (aw->cancel_requested) {
        finish_batch(aw);
        return;
    }

    aw->current_index++;
    start_next_job(aw);
}

static void start_next_job(AppWindow *aw) {
    GtkTreeIter iter;
    if (aw->current_index >= aw->total_jobs || aw->cancel_requested ||
        !get_iter_at_index(aw->store, aw->current_index, &iter))
    {
        finish_batch(aw);
        return;
    }

    char *in_path = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(aw->store), &iter, COL_PATH, &in_path, -1);

    char *custom_dir = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->radio_custom_dir))
                           ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(aw->dir_chooser))
                           : NULL;
    char *out_path = pdf_compressor_make_output_path(in_path, custom_dir);
    g_free(custom_dir);

    gtk_list_store_set(aw->store, &iter,
                       COL_STATUS, "Сжатие…",
                       COL_OUTPUT_SIZE_STR, "—",
                       COL_ERROR_DETAIL, "",
                       -1);

    char *bar_text = g_strdup_printf("Файл %d из %d…", aw->current_index + 1, aw->total_jobs);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(aw->progress_bar), bar_text);
    g_free(bar_text);

    stop_pulse_timer(aw);
    aw->pulse_timer_id = g_timeout_add(100, on_pulse_tick, aw);

    PdfCompressOptions opts = collect_options(aw);
    aw->active_job = pdf_compressor_start(
        aw->gs_path, in_path, out_path, &opts,
        on_job_progress, on_job_done, aw);

    g_free(in_path);
    g_free(out_path);
}

static void on_add_clicked(GtkButton *btn G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Выбрать PDF-файлы",
        GTK_WINDOW(aw->window),
        GTK_FILE_CHOOSER_ACTION_OPEN,
        "Отмена", GTK_RESPONSE_CANCEL,
        "Добавить", GTK_RESPONSE_ACCEPT,
        NULL);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dlg), TRUE);

    GtkFileFilter *f_pdf = gtk_file_filter_new();
    gtk_file_filter_set_name(f_pdf, "PDF-документы (*.pdf)");
    gtk_file_filter_add_mime_type(f_pdf, "application/pdf");
    gtk_file_filter_add_pattern(f_pdf, "*.pdf");
    gtk_file_filter_add_pattern(f_pdf, "*.PDF");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), f_pdf);

    GtkFileFilter *f_all = gtk_file_filter_new();
    gtk_file_filter_set_name(f_all, "Все файлы (*)");
    gtk_file_filter_add_pattern(f_all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), f_all);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dlg));
        for (GSList *l = files; l != NULL; l = l->next) {
            pdf_window_add_path(aw->window, (const char *)l->data);
            g_free(l->data);
        }
        g_slist_free(files);
    }

    gtk_widget_destroy(dlg);
}

static void on_remove_clicked(GtkButton *btn G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(aw->tree_view));
    GtkTreeModel *model = NULL;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);

    GList *refs = NULL;
    for (GList *l = rows; l != NULL; l = l->next) {
        refs = g_list_prepend(refs, gtk_tree_row_reference_new(model, (GtkTreePath *)l->data));
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);

    for (GList *l = refs; l != NULL; l = l->next) {
        GtkTreePath *path = gtk_tree_row_reference_get_path((GtkTreeRowReference *)l->data);
        if (path) {
            GtkTreeIter iter;
            if (gtk_tree_model_get_iter(model, &iter, path)) {
                gtk_list_store_remove(aw->store, &iter);
            }
            gtk_tree_path_free(path);
        }
    }
    g_list_free_full(refs, (GDestroyNotify)gtk_tree_row_reference_free);

    update_controls_sensitivity(aw);
}

static void on_clear_clicked(GtkButton *btn G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    gtk_list_store_clear(aw->store);
    gtk_label_set_text(GTK_LABEL(aw->summary_label), DEFAULT_HINT);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(aw->progress_bar), 0.0);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(aw->progress_bar), "");
    update_controls_sensitivity(aw);
}

static void on_run_clicked(GtkButton *btn G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    if (aw->running || !aw->gs_path) return;

    int count = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(aw->store), NULL);
    if (count <= 0) return;

    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(aw->radio_custom_dir))) {
        char *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(aw->dir_chooser));
        bool ok = (dir && g_file_test(dir, G_FILE_TEST_IS_DIR));
        g_free(dir);
        if (!ok) {
            GtkWidget *msg = gtk_message_dialog_new(
                GTK_WINDOW(aw->window), GTK_DIALOG_MODAL,
                GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                "Выберите существующую папку для сохранения результатов.");
            gtk_dialog_run(GTK_DIALOG(msg));
            gtk_widget_destroy(msg);
            return;
        }
    }

    aw->running = true;
    aw->cancel_requested = false;
    aw->total_jobs = count;
    aw->current_index = 0;
    aw->succeeded_jobs = 0;
    aw->failed_jobs = 0;
    aw->total_in_bytes = 0;
    aw->total_out_bytes = 0;

    gtk_label_set_text(GTK_LABEL(aw->summary_label), "Выполняется сжатие…");
    update_controls_sensitivity(aw);
    start_next_job(aw);
}

static void on_cancel_clicked(GtkButton *btn G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    if (!aw->running) return;
    aw->cancel_requested = true;
    if (aw->active_job) {
        pdf_compressor_cancel(aw->active_job);
    }
}

static void on_preset_changed(GtkComboBox *combo, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    const char *id = gtk_combo_box_get_active_id(combo);
    gtk_widget_set_visible(aw->custom_box, g_strcmp0(id, "custom") == 0);
}

static void on_output_mode_toggled(GtkToggleButton *btn G_GNUC_UNUSED, gpointer user_data) {
    update_controls_sensitivity((AppWindow *)user_data);
}

static void on_info_bar_response(GtkInfoBar *bar G_GNUC_UNUSED, gint response_id, gpointer user_data) {
    if (response_id == GTK_RESPONSE_APPLY) {
        check_ghostscript((AppWindow *)user_data);
    }
}

static void on_row_activated(GtkTreeView *tv G_GNUC_UNUSED,
                             GtkTreePath *path,
                             GtkTreeViewColumn *col G_GNUC_UNUSED,
                             gpointer user_data)
{
    AppWindow *aw = (AppWindow *)user_data;
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(GTK_TREE_MODEL(aw->store), &iter, path)) return;

    char *err = NULL;
    char *name = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(aw->store), &iter,
                       COL_DISPLAY_NAME, &name,
                       COL_ERROR_DETAIL, &err,
                       -1);
    if (err && *err) {
        GtkWidget *dlg = gtk_message_dialog_new(
            GTK_WINDOW(aw->window), GTK_DIALOG_MODAL,
            GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
            "Ошибка при сжатии «%s»", name ? name : "");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", err);
        gtk_dialog_run(GTK_DIALOG(dlg));
        gtk_widget_destroy(dlg);
    }
    g_free(err);
    g_free(name);
}

static void on_drag_data_received(GtkWidget *widget G_GNUC_UNUSED,
                                  GdkDragContext *ctx,
                                  gint x G_GNUC_UNUSED,
                                  gint y G_GNUC_UNUSED,
                                  GtkSelectionData *data,
                                  guint info G_GNUC_UNUSED,
                                  guint time,
                                  gpointer user_data)
{
    AppWindow *aw = (AppWindow *)user_data;
    gboolean success = FALSE;

    char **uris = gtk_selection_data_get_uris(data);
    if (uris) {
        for (int i = 0; uris[i] != NULL; i++) {
            char *path = g_filename_from_uri(uris[i], NULL, NULL);
            if (path) {
                pdf_window_add_path(aw->window, path);
                g_free(path);
                success = TRUE;
            }
        }
        g_strfreev(uris);
    }

    gtk_drag_finish(ctx, success, FALSE, time);
}

static void on_window_destroy(GtkWidget *widget G_GNUC_UNUSED, gpointer user_data) {
    AppWindow *aw = (AppWindow *)user_data;
    stop_pulse_timer(aw);
    if (aw->active_job) {
        pdf_compressor_free(aw->active_job);
        aw->active_job = NULL;
    }
    g_free(aw->gs_path);
    g_free(aw);
}

/* --- UI section builders --- */

static void build_info_bar(AppWindow *aw, GtkBox *root) {
    aw->info_bar = gtk_info_bar_new();
    gtk_info_bar_set_message_type(GTK_INFO_BAR(aw->info_bar), GTK_MESSAGE_WARNING);
    gtk_info_bar_add_button(GTK_INFO_BAR(aw->info_bar), "Проверить снова", GTK_RESPONSE_APPLY);

    aw->info_label = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(aw->info_label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(aw->info_label), 0.0f);
    gtk_container_add(GTK_CONTAINER(gtk_info_bar_get_content_area(GTK_INFO_BAR(aw->info_bar))),
                      aw->info_label);
    g_signal_connect(aw->info_bar, "response", G_CALLBACK(on_info_bar_response), aw);
    gtk_box_pack_start(root, aw->info_bar, FALSE, FALSE, 0);
}

static void append_text_column(GtkTreeView *tv, const char *title, int col_id,
                               int min_width, bool expand, bool ellipsize)
{
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    if (ellipsize) {
        g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
    }
    GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(title, r, "text", col_id, NULL);
    if (min_width > 0) gtk_tree_view_column_set_min_width(col, min_width);
    if (expand) {
        gtk_tree_view_column_set_expand(col, TRUE);
        gtk_tree_view_column_set_resizable(col, TRUE);
    }
    gtk_tree_view_append_column(tv, col);
}

static void build_file_list(AppWindow *aw, GtkBox *root) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    aw->btn_add = gtk_button_new_with_label("Добавить PDF…");
    aw->btn_remove = gtk_button_new_with_label("Удалить");
    aw->btn_clear = gtk_button_new_with_label("Очистить");
    g_signal_connect(aw->btn_add, "clicked", G_CALLBACK(on_add_clicked), aw);
    g_signal_connect(aw->btn_remove, "clicked", G_CALLBACK(on_remove_clicked), aw);
    g_signal_connect(aw->btn_clear, "clicked", G_CALLBACK(on_clear_clicked), aw);
    gtk_box_pack_start(GTK_BOX(bar), aw->btn_add, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), aw->btn_remove, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), aw->btn_clear, FALSE, FALSE, 0);
    gtk_box_pack_start(root, bar, FALSE, FALSE, 0);

    aw->store = gtk_list_store_new(NUM_COLS,
                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    aw->tree_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(aw->store));
    g_object_unref(aw->store); /* tree_view now holds the reference */

    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(aw->tree_view)),
                                GTK_SELECTION_MULTIPLE);
    gtk_tree_view_set_tooltip_column(GTK_TREE_VIEW(aw->tree_view), COL_PATH);
    g_signal_connect(aw->tree_view, "row-activated", G_CALLBACK(on_row_activated), aw);

    GtkTreeView *tv = GTK_TREE_VIEW(aw->tree_view);
    append_text_column(tv, "Файл",         COL_DISPLAY_NAME,    0,   true,  true);
    append_text_column(tv, "Исходный",     COL_INPUT_SIZE_STR,  95,  false, false);
    append_text_column(tv, "После сжатия", COL_OUTPUT_SIZE_STR, 145, false, false);
    append_text_column(tv, "Статус",       COL_STATUS,          145, false, false);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_widget_set_size_request(scroll, -1, 180);
    gtk_container_add(GTK_CONTAINER(scroll), aw->tree_view);
    gtk_box_pack_start(root, scroll, TRUE, TRUE, 0);
}

static void build_options_panel(AppWindow *aw, GtkBox *root) {
    /* Output destination */
    GtkWidget *out_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    aw->radio_same_dir = gtk_radio_button_new_with_label(NULL, "Рядом с исходным (_compressed.pdf)");
    aw->radio_custom_dir = gtk_radio_button_new_with_label_from_widget(
        GTK_RADIO_BUTTON(aw->radio_same_dir), "В папку:");
    aw->dir_chooser = gtk_file_chooser_button_new("Выберите папку", GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER);
    g_signal_connect(aw->radio_same_dir, "toggled", G_CALLBACK(on_output_mode_toggled), aw);
    g_signal_connect(aw->radio_custom_dir, "toggled", G_CALLBACK(on_output_mode_toggled), aw);
    gtk_box_pack_start(GTK_BOX(out_box), aw->radio_same_dir, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(out_box), aw->radio_custom_dir, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(out_box), aw->dir_chooser, TRUE, TRUE, 0);
    gtk_box_pack_start(root, out_box, FALSE, FALSE, 0);

    /* Quality preset */
    GtkWidget *preset_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(preset_row), gtk_label_new("Качество:"), FALSE, FALSE, 0);

    aw->combo_preset = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_preset), "screen",   "Экран — низкое (72 dpi)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_preset), "ebook",    "Электронная книга — среднее (150 dpi)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_preset), "printer",  "Печать — высокое (300 dpi)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_preset), "prepress", "Типография — максимальное (300 dpi)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_preset), "custom",   "Свой DPI и качество JPEG");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(aw->combo_preset), "ebook");
    g_signal_connect(aw->combo_preset, "changed", G_CALLBACK(on_preset_changed), aw);
    gtk_box_pack_start(GTK_BOX(preset_row), aw->combo_preset, TRUE, TRUE, 0);
    gtk_box_pack_start(root, preset_row, FALSE, FALSE, 0);

    /* Custom DPI & JPEG quality (shown only for "custom" preset) */
    aw->custom_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(aw->custom_box), gtk_label_new("Разрешение (DPI):"), FALSE, FALSE, 0);
    aw->spin_dpi = gtk_spin_button_new_with_range(36, 600, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(aw->spin_dpi), 150);
    gtk_box_pack_start(GTK_BOX(aw->custom_box), aw->spin_dpi, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(aw->custom_box), gtk_label_new("Качество JPEG (10–100):"), FALSE, FALSE, 0);
    aw->spin_quality = gtk_spin_button_new_with_range(10, 100, 5);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(aw->spin_quality), 75);
    gtk_box_pack_start(GTK_BOX(aw->custom_box), aw->spin_quality, FALSE, FALSE, 0);
    gtk_box_pack_start(root, aw->custom_box, FALSE, FALSE, 0);

    /* Advanced expander */
    GtkWidget *expander = gtk_expander_new("Дополнительные параметры");
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_widget_set_margin_top(grid, 6);

    GtkWidget *lbl_compat = gtk_label_new("Версия PDF:");
    gtk_label_set_xalign(GTK_LABEL(lbl_compat), 0.0f);
    aw->combo_compat = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_compat), "1.5", "PDF 1.5 (рекомендуется, сжатие потоков)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_compat), "1.7", "PDF 1.7");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(aw->combo_compat), "1.4", "PDF 1.4 (максимальная совместимость)");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(aw->combo_compat), "1.5");

    aw->check_grayscale = gtk_check_button_new_with_label("Перевести в оттенки серого (Ч/Б)");
    aw->check_dedup = gtk_check_button_new_with_label("Дедупликация повторяющихся изображений");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(aw->check_dedup), TRUE);
    aw->check_keep_orig = gtk_check_button_new_with_label("Оставить оригинал, если сжатый файл получился больше");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(aw->check_keep_orig), TRUE);

    gtk_grid_attach(GTK_GRID(grid), lbl_compat,          0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), aw->combo_compat,    1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), aw->check_grayscale, 0, 1, 2, 1);
    gtk_grid_attach(GTK_GRID(grid), aw->check_dedup,     0, 2, 2, 1);
    gtk_grid_attach(GTK_GRID(grid), aw->check_keep_orig, 0, 3, 2, 1);
    gtk_container_add(GTK_CONTAINER(expander), grid);
    gtk_box_pack_start(root, expander, FALSE, FALSE, 0);
}

static void build_bottom_bar(AppWindow *aw, GtkBox *root) {
    aw->progress_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(aw->progress_bar), TRUE);
    gtk_box_pack_start(root, aw->progress_bar, FALSE, FALSE, 0);

    GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    aw->summary_label = gtk_label_new(DEFAULT_HINT);
    gtk_label_set_xalign(GTK_LABEL(aw->summary_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(aw->summary_label), PANGO_ELLIPSIZE_END);

    aw->btn_cancel = gtk_button_new_with_label("Отмена");
    aw->btn_run = gtk_button_new_with_label("Сжать");
    gtk_style_context_add_class(gtk_widget_get_style_context(aw->btn_run), "suggested-action");
    g_signal_connect(aw->btn_run, "clicked", G_CALLBACK(on_run_clicked), aw);
    g_signal_connect(aw->btn_cancel, "clicked", G_CALLBACK(on_cancel_clicked), aw);

    gtk_box_pack_start(GTK_BOX(bottom), aw->summary_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(bottom), aw->btn_run, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bottom), aw->btn_cancel, FALSE, FALSE, 0);
    gtk_box_pack_start(root, bottom, FALSE, FALSE, 0);
}

#ifdef __APPLE__
extern void pdf_macos_set_dock_icon(const char *png_path);
#endif

static void setup_window_icon(GtkWindow *window) {
#ifdef __APPLE__
    if (g_file_test("data/icons/256.png", G_FILE_TEST_IS_REGULAR)) {
        pdf_macos_set_dock_icon("data/icons/256.png");
    }
#endif

    GtkIconTheme *theme = gtk_icon_theme_get_default();
    if (theme && gtk_icon_theme_has_icon(theme, "pdf-compress")) {
        gtk_window_set_icon_name(window, "pdf-compress");
        return;
    }

    /* Fallback for uninstalled runs (./pdf-compress), macOS, and Windows */
    static const char *const sizes[] = { "16", "24", "32", "48", "64", "96", "128", "256" };
    GList *icons = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(sizes); i++) {
        char *path = g_strdup_printf("data/icons/%s.png", sizes[i]);
        GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
        if (pb) {
            icons = g_list_append(icons, pb);
        }
    }

    if (icons) {
        gtk_window_set_icon_list(window, icons);
        g_list_free_full(icons, g_object_unref);
    } else {
        gtk_window_set_icon_name(window, "pdf-compress");
    }
}

GtkWidget *pdf_window_new(GtkApplication *app) {
    AppWindow *aw = g_new0(AppWindow, 1);

    aw->window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(aw->window), "Сжатие PDF");
    setup_window_icon(GTK_WINDOW(aw->window));
    gtk_window_set_default_size(GTK_WINDOW(aw->window), 760, 560);
    g_object_set_data(G_OBJECT(aw->window), "app-window", aw);
    g_signal_connect(aw->window, "destroy", G_CALLBACK(on_window_destroy), aw);

    gtk_drag_dest_set(aw->window, GTK_DEST_DEFAULT_ALL, NULL, 0, GDK_ACTION_COPY);
    gtk_drag_dest_add_uri_targets(aw->window);
    g_signal_connect(aw->window, "drag-data-received",
                     G_CALLBACK(on_drag_data_received), aw);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(root), 12);
    gtk_container_add(GTK_CONTAINER(aw->window), root);

    build_info_bar(aw, GTK_BOX(root));
    build_file_list(aw, GTK_BOX(root));
    build_options_panel(aw, GTK_BOX(root));
    build_bottom_bar(aw, GTK_BOX(root));

    gtk_widget_show_all(aw->window);
    gtk_widget_hide(aw->custom_box);
    gtk_widget_hide(aw->btn_cancel);

    check_ghostscript(aw);
    return aw->window;
}
