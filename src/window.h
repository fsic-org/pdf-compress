#ifndef PDF_COMPRESS_WINDOW_H
#define PDF_COMPRESS_WINDOW_H

#include <gtk/gtk.h>

GtkWidget *pdf_window_new(GtkApplication *app);

/* Adds a local file path (or scans a directory for PDFs) into the window's queue. */
void pdf_window_add_path(GtkWidget *window, const char *path);

#endif /* PDF_COMPRESS_WINDOW_H */
