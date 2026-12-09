#include "window.h"

static GtkWidget *ensure_window(GtkApplication *app) {
    GtkWindow *win = gtk_application_get_active_window(app);
    if (win) {
        gtk_window_present(win);
        return GTK_WIDGET(win);
    }
    return pdf_window_new(app);
}

static void on_activate(GtkApplication *app, gpointer user_data G_GNUC_UNUSED) {
    ensure_window(app);
}

static void on_open(GtkApplication *app,
                    GFile **files,
                    gint n_files,
                    const gchar *hint G_GNUC_UNUSED,
                    gpointer user_data G_GNUC_UNUSED)
{
    GtkWidget *win = ensure_window(app);
    for (gint i = 0; i < n_files; i++) {
        char *path = g_file_get_path(files[i]);
        if (path) {
            pdf_window_add_path(win, path);
            g_free(path);
        }
    }
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new(
        "io.github.pdf_compress",
        G_APPLICATION_HANDLES_OPEN);

    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(on_open), NULL);

    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
