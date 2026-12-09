#ifndef PDF_COMPRESS_COMPRESSOR_H
#define PDF_COMPRESS_COMPRESSOR_H

#include <gio/gio.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    PDF_PRESET_SCREEN = 0,   /* 72 dpi */
    PDF_PRESET_EBOOK,        /* 150 dpi */
    PDF_PRESET_PRINTER,      /* 300 dpi */
    PDF_PRESET_PREPRESS,     /* 300 dpi, color preserving */
    PDF_PRESET_CUSTOM        /* user DPI + JPEG quality */
} PdfPreset;

typedef struct {
    PdfPreset preset;
    int custom_dpi;              /* used when preset == PDF_PRESET_CUSTOM (36..600) */
    int jpeg_quality;            /* used when preset == PDF_PRESET_CUSTOM (10..100) */
    const char *compat_level;    /* "1.4", "1.5", "1.7" */
    bool grayscale;
    bool deduplicate_images;
    bool keep_original_if_larger;
} PdfCompressOptions;

typedef struct _PdfCompressor PdfCompressor;

/* Borrowed strings are valid only for the duration of PdfDoneCallback. */
typedef struct {
    bool success;
    bool cancelled;
    bool kept_original;
    int64_t input_size;
    int64_t output_size;
    const char *output_path;
    const char *error_message;   /* NULL on success */
} PdfCompressResult;

typedef void (*PdfProgressCallback)(int current_page, int total_pages, gpointer user_data);
typedef void (*PdfDoneCallback)(const PdfCompressResult *result, gpointer user_data);

/* Finds Ghostscript binary across Linux, macOS, and Windows.
 * Returns a newly allocated path (free with g_free), or NULL if not found. */
char *pdf_compressor_find_gs(void);

/* Builds an output path next to input_path ("<name>_compressed.pdf")
 * or inside output_dir if non-NULL. Free with g_free(). */
char *pdf_compressor_make_output_path(const char *input_path, const char *output_dir);

/* Formats a byte count into a human-readable string (e.g. "12.40 МБ"). Free with g_free(). */
char *pdf_format_size(int64_t bytes);

/* Starts an asynchronous compression job. Callbacks always run on the default GMainContext. */
PdfCompressor *pdf_compressor_start(
    const char *gs_path,
    const char *input_path,
    const char *output_path,
    const PdfCompressOptions *options,
    PdfProgressCallback on_progress,
    PdfDoneCallback on_done,
    gpointer user_data);

/* Requests cancellation of an active compression job. Safe to call after completion. */
void pdf_compressor_cancel(PdfCompressor *comp);

/* Releases caller's reference. If still running, cancels the job first and suppresses callbacks. */
void pdf_compressor_free(PdfCompressor *comp);

#endif /* PDF_COMPRESS_COMPRESSOR_H */
