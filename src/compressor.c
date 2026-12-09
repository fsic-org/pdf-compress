#include "compressor.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define STDERR_CAP_BYTES 8192

struct _PdfCompressor {
    int ref_count;
    GSubprocess *proc;
    GCancellable *cancellable;
    GDataInputStream *stdout_stream;
    GInputStream *stderr_stream;
    GString *stderr_buf;
    guint8 stderr_chunk[1024];

    char *input_path;
    char *output_path;
    char *temp_path;
    bool keep_original_if_larger;
    int64_t input_size;

    int total_pages;
    int current_page;

    bool proc_exited;
    bool stderr_eof;
    bool cancelled;
    bool finished;
    bool freed_by_owner;

    PdfProgressCallback on_progress;
    PdfDoneCallback on_done;
    gpointer user_data;
};

static PdfCompressor *compressor_ref(PdfCompressor *c) {
    c->ref_count++;
    return c;
}

static void compressor_unref(PdfCompressor *c) {
    if (!c || --c->ref_count > 0) return;

    g_clear_object(&c->stdout_stream);
    g_clear_object(&c->stderr_stream);
    g_clear_object(&c->proc);
    g_clear_object(&c->cancellable);
    if (c->stderr_buf) {
        g_string_free(c->stderr_buf, TRUE);
    }
    g_free(c->input_path);
    g_free(c->output_path);
    g_free(c->temp_path);
    g_free(c);
}

char *pdf_compressor_find_gs(void) {
#ifdef G_OS_WIN32
    static const char *const candidates[] = {
        "gswin64c.exe", "gswin32c.exe", "gs.exe",
        "gswin64c", "gswin32c", "gs"
    };
#else
    static const char *const candidates[] = { "gs" };
#endif

    for (gsize i = 0; i < G_N_ELEMENTS(candidates); i++) {
        char *found = g_find_program_in_path(candidates[i]);
        if (found) return found;
    }

#ifdef __APPLE__
    /* macOS GUI apps launched from Finder/Dock often lack Homebrew in PATH */
    static const char *const fallback_paths[] = {
        "/opt/homebrew/bin/gs",
        "/usr/local/bin/gs",
        "/opt/local/bin/gs"
    };
#elif !defined(G_OS_WIN32)
    static const char *const fallback_paths[] = {
        "/usr/bin/gs",
        "/usr/local/bin/gs"
    };
#endif

#ifndef G_OS_WIN32
    for (gsize i = 0; i < G_N_ELEMENTS(fallback_paths); i++) {
        if (g_file_test(fallback_paths[i], G_FILE_TEST_IS_EXECUTABLE)) {
            return g_strdup(fallback_paths[i]);
        }
    }
#endif

    return NULL;
}

char *pdf_compressor_make_output_path(const char *input_path, const char *output_dir) {
    char *basename = g_path_get_basename(input_path);
    char *dir = output_dir ? g_strdup(output_dir) : g_path_get_dirname(input_path);

    char *lower = g_ascii_strdown(basename, -1);
    size_t base_len = strlen(basename);
    char *stem = (g_str_has_suffix(lower, ".pdf") && base_len > 4)
                     ? g_strndup(basename, base_len - 4)
                     : g_strdup(basename);
    g_free(lower);
    g_free(basename);

    char *out_name = output_dir
                         ? g_strdup_printf("%s.pdf", stem)
                         : g_strdup_printf("%s_compressed.pdf", stem);
    char *result = g_build_filename(dir, out_name, NULL);

    /* Avoid overwriting input when output_dir equals input's directory */
    if (output_dir) {
        GFile *f_in = g_file_new_for_path(input_path);
        GFile *f_out = g_file_new_for_path(result);
        if (g_file_equal(f_in, f_out)) {
            g_free(result);
            g_free(out_name);
            out_name = g_strdup_printf("%s_compressed.pdf", stem);
            result = g_build_filename(dir, out_name, NULL);
        }
        g_object_unref(f_in);
        g_object_unref(f_out);
    }

    g_free(stem);
    g_free(out_name);
    g_free(dir);
    return result;
}

char *pdf_format_size(int64_t bytes) {
    if (bytes < 0)    return g_strdup("—");
    if (bytes < 1024) return g_strdup_printf("%" G_GINT64_FORMAT " Б", bytes);

    double kb = (double)bytes / 1024.0;
    if (kb < 1024.0) return g_strdup_printf("%.1f КБ", kb);

    double mb = kb / 1024.0;
    if (mb < 1024.0) return g_strdup_printf("%.2f МБ", mb);

    return g_strdup_printf("%.2f ГБ", mb / 1024.0);
}

static int64_t query_regular_file_size(const char *path, GError **error) {
    GFile *file = g_file_new_for_path(path);
    GFileInfo *info = g_file_query_info(
        file,
        G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NONE,
        NULL,
        error);
    g_object_unref(file);
    if (!info) return -1;

    if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR) {
        g_object_unref(info);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                    "Указанный путь не является обычным файлом");
        return -1;
    }

    int64_t size = (int64_t)g_file_info_get_size(info);
    g_object_unref(info);
    return size;
}

static void cleanup_temp_file(const char *temp_path) {
    if (!temp_path) return;
    GFile *f = g_file_new_for_path(temp_path);
    g_file_delete(f, NULL, NULL);
    g_object_unref(f);
}

static void emit_result(PdfCompressor *c, const PdfCompressResult *res) {
    if (!c->freed_by_owner && c->on_done) {
        c->on_done(res, c->user_data);
    }
}

static void finish_with_error(PdfCompressor *c, const char *message) {
    if (c->finished) return;
    c->finished = true;

    cleanup_temp_file(c->temp_path);

    PdfCompressResult res = {
        .success = false,
        .cancelled = c->cancelled,
        .kept_original = false,
        .input_size = c->input_size,
        .output_size = -1,
        .output_path = c->output_path,
        .error_message = message,
    };
    emit_result(c, &res);
}

static void G_GNUC_PRINTF(2, 3) finish_with_error_fmt(PdfCompressor *c, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char *msg = g_strdup_vprintf(fmt, args);
    va_end(args);

    finish_with_error(c, msg);
    g_free(msg);
}

typedef struct {
    PdfCompressor *comp;
    char *message;
} DeferredError;

static gboolean on_deferred_error(gpointer data) {
    DeferredError *de = (DeferredError *)data;
    finish_with_error(de->comp, de->message);
    compressor_unref(de->comp);
    g_free(de->message);
    g_free(de);
    return G_SOURCE_REMOVE;
}

/* Schedules an error callback on the main loop so pdf_compressor_start() never invokes on_done synchronously. */
static void G_GNUC_PRINTF(2, 3) fail_async(PdfCompressor *c, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char *msg = g_strdup_vprintf(fmt, args);
    va_end(args);

    DeferredError *de = g_new0(DeferredError, 1);
    de->comp = compressor_ref(c);
    de->message = msg;
    g_idle_add(on_deferred_error, de);
}

static void parse_gs_stdout_line(PdfCompressor *c, const char *line) {
    int first = 0, last = 0;
    if (sscanf(line, "Processing pages %d through %d.", &first, &last) == 2 && last > 0) {
        c->total_pages = last;
    } else {
        int page = 0;
        if (sscanf(line, "Page %d", &page) != 1 || page <= 0) {
            return;
        }
        c->current_page = page;
    }

    if (!c->freed_by_owner && c->on_progress) {
        c->on_progress(c->current_page, c->total_pages, c->user_data);
    }
}

static void finalize_if_ready(PdfCompressor *c);

static void on_stdout_line_read(GObject *source, GAsyncResult *res, gpointer user_data) {
    PdfCompressor *c = (PdfCompressor *)user_data;
    GError *err = NULL;
    char *line = g_data_input_stream_read_line_finish_utf8(
        G_DATA_INPUT_STREAM(source), res, NULL, &err);

    if (line) {
        if (!c->finished && !c->cancelled) {
            parse_gs_stdout_line(c, line);
            g_data_input_stream_read_line_async(
                c->stdout_stream,
                G_PRIORITY_DEFAULT,
                c->cancellable,
                on_stdout_line_read,
                compressor_ref(c));
        }
        g_free(line);
    } else {
        g_clear_error(&err);
    }

    compressor_unref(c);
}

static void on_stderr_chunk_read(GObject *source, GAsyncResult *res, gpointer user_data) {
    PdfCompressor *c = (PdfCompressor *)user_data;
    GError *err = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), res, &err);

    if (n > 0) {
        if (c->stderr_buf->len < STDERR_CAP_BYTES) {
            g_string_append_len(c->stderr_buf, (const char *)c->stderr_chunk, n);
        }
        if (!c->finished && !c->cancelled) {
            g_input_stream_read_async(
                c->stderr_stream,
                c->stderr_chunk,
                sizeof(c->stderr_chunk),
                G_PRIORITY_DEFAULT,
                c->cancellable,
                on_stderr_chunk_read,
                compressor_ref(c));
            compressor_unref(c);
            return;
        }
    } else {
        g_clear_error(&err);
    }

    c->stderr_eof = true;
    finalize_if_ready(c);
    compressor_unref(c);
}

static bool finalize_output_file(PdfCompressor *c, int64_t *out_size, bool *kept_original) {
    GError *err = NULL;
    int64_t tmp_size = query_regular_file_size(c->temp_path, &err);
    if (tmp_size < 0) {
        finish_with_error_fmt(c, "Не удалось прочитать выходной файл: %s",
                              err ? err->message : "неизвестная ошибка");
        g_clear_error(&err);
        return false;
    }

    if (c->keep_original_if_larger && c->input_size > 0 && tmp_size >= c->input_size) {
        cleanup_temp_file(c->temp_path);

        GFile *f_in = g_file_new_for_path(c->input_path);
        GFile *f_out = g_file_new_for_path(c->output_path);
        if (!g_file_equal(f_in, f_out)) {
            g_file_copy(f_in, f_out, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &err);
        }
        g_object_unref(f_in);
        g_object_unref(f_out);

        if (err) {
            finish_with_error_fmt(c, "Не удалось сохранить исходный файл: %s", err->message);
            g_clear_error(&err);
            return false;
        }
        *kept_original = true;
        *out_size = c->input_size;
        return true;
    }

    GFile *f_tmp = g_file_new_for_path(c->temp_path);
    GFile *f_out = g_file_new_for_path(c->output_path);
    gboolean moved = g_file_move(f_tmp, f_out, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &err);
    g_object_unref(f_tmp);
    g_object_unref(f_out);

    if (!moved) {
        finish_with_error_fmt(c, "Не удалось переместить результат в «%s»: %s",
                              c->output_path, err ? err->message : "неизвестная ошибка");
        g_clear_error(&err);
        return false;
    }

    *kept_original = false;
    *out_size = tmp_size;
    return true;
}

static void finalize_if_ready(PdfCompressor *c) {
    if (c->finished || !c->proc_exited) return;

    if (c->cancelled) {
        finish_with_error(c, "Операция отменена пользователем");
        return;
    }

    if (!g_subprocess_get_successful(c->proc)) {
        /* Wait for stderr pipe EOF so error diagnostics are never truncated */
        if (!c->stderr_eof) return;

        int code = g_subprocess_get_if_exited(c->proc)
                       ? g_subprocess_get_exit_status(c->proc)
                       : -1;
        g_strstrip(c->stderr_buf->str);
        if (c->stderr_buf->str[0] != '\0') {
            finish_with_error_fmt(c, "Ghostscript завершился с кодом %d:\n%s",
                                  code, c->stderr_buf->str);
        } else {
            finish_with_error_fmt(c, "Ghostscript завершился с ошибкой (код %d)", code);
        }
        return;
    }

    int64_t out_size = 0;
    bool kept_original = false;
    if (!finalize_output_file(c, &out_size, &kept_original)) {
        return;
    }

    c->finished = true;
    PdfCompressResult result = {
        .success = true,
        .cancelled = false,
        .kept_original = kept_original,
        .input_size = c->input_size,
        .output_size = out_size,
        .output_path = c->output_path,
        .error_message = NULL,
    };
    emit_result(c, &result);
}

static void on_subprocess_done(GObject *source, GAsyncResult *res, gpointer user_data) {
    PdfCompressor *c = (PdfCompressor *)user_data;
    GError *err = NULL;
    gboolean ok = g_subprocess_wait_finish(G_SUBPROCESS(source), res, &err);

    if (!c->finished) {
        if (c->cancelled) {
            finish_with_error(c, "Операция отменена пользователем");
        } else if (!ok) {
            finish_with_error_fmt(c, "Ошибка ожидания Ghostscript: %s",
                                  err ? err->message : "неизвестная ошибка");
        } else {
            c->proc_exited = true;
            finalize_if_ready(c);
        }
    }

    g_clear_error(&err);
    compressor_unref(c);
}

static char *make_temp_path_for(const char *output_path) {
    char *dir = g_path_get_dirname(output_path);
    char *base = g_path_get_basename(output_path);
    char *name = g_strdup_printf(".%s.%08x.tmp", base, g_random_int());
    char *tmp = g_build_filename(dir, name, NULL);
    g_free(dir);
    g_free(base);
    g_free(name);
    return tmp;
}

static const char *preset_to_gs_name(PdfPreset preset) {
    switch (preset) {
        case PDF_PRESET_SCREEN:   return "screen";
        case PDF_PRESET_EBOOK:    return "ebook";
        case PDF_PRESET_PRINTER:  return "printer";
        case PDF_PRESET_PREPRESS: return "prepress";
        case PDF_PRESET_CUSTOM:   return "ebook";
    }
    return "ebook";
}

static GPtrArray *build_gs_argv(const char *gs_path,
                                const char *input_path,
                                const char *temp_path,
                                const PdfCompressOptions *options)
{
    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    const char *compat = (options && options->compat_level) ? options->compat_level : "1.5";
    PdfPreset preset = options ? options->preset : PDF_PRESET_EBOOK;

    g_ptr_array_add(argv, g_strdup(gs_path));
    g_ptr_array_add(argv, g_strdup("-sDEVICE=pdfwrite"));
    g_ptr_array_add(argv, g_strdup("-dSAFER"));
    g_ptr_array_add(argv, g_strdup("-dNOPAUSE"));
    g_ptr_array_add(argv, g_strdup("-dBATCH"));
    g_ptr_array_add(argv, g_strdup_printf("-dCompatibilityLevel=%s", compat));
    g_ptr_array_add(argv, g_strdup_printf("-dPDFSETTINGS=/%s", preset_to_gs_name(preset)));
    g_ptr_array_add(argv, g_strdup("-dCompressFonts=true"));
    g_ptr_array_add(argv, g_strdup("-dSubsetFonts=true"));

    guint n_threads = g_get_num_processors();
    if (n_threads > 1) {
        g_ptr_array_add(argv, g_strdup_printf("-dNumRenderingThreads=%u", n_threads));
    }

    if (!options || options->deduplicate_images) {
        g_ptr_array_add(argv, g_strdup("-dDetectDuplicateImages=true"));
    }

    if (options && options->grayscale) {
        g_ptr_array_add(argv, g_strdup("-sColorConversionStrategy=Gray"));
        g_ptr_array_add(argv, g_strdup("-dProcessColorModel=/DeviceGray"));
    }

    if (options && preset == PDF_PRESET_CUSTOM) {
        int dpi = CLAMP(options->custom_dpi, 36, 600);
        int quality = CLAMP(options->jpeg_quality, 10, 100);
        g_ptr_array_add(argv, g_strdup("-dDownsampleColorImages=true"));
        g_ptr_array_add(argv, g_strdup("-dColorImageDownsampleType=/Bicubic"));
        g_ptr_array_add(argv, g_strdup_printf("-dColorImageResolution=%d", dpi));
        g_ptr_array_add(argv, g_strdup("-dDownsampleGrayImages=true"));
        g_ptr_array_add(argv, g_strdup("-dGrayImageDownsampleType=/Bicubic"));
        g_ptr_array_add(argv, g_strdup_printf("-dGrayImageResolution=%d", dpi));
        g_ptr_array_add(argv, g_strdup("-dDownsampleMonoImages=true"));
        g_ptr_array_add(argv, g_strdup("-dMonoImageDownsampleType=/Subsample"));
        g_ptr_array_add(argv, g_strdup_printf("-dMonoImageResolution=%d", dpi));
        g_ptr_array_add(argv, g_strdup_printf("-dJPEGQ=%d", quality));
    }

    g_ptr_array_add(argv, g_strdup_printf("-sOutputFile=%s", temp_path));
    g_ptr_array_add(argv, g_strdup("-f"));
    g_ptr_array_add(argv, g_strdup(input_path));
    g_ptr_array_add(argv, NULL);
    return argv;
}

PdfCompressor *pdf_compressor_start(
    const char *gs_path,
    const char *input_path,
    const char *output_path,
    const PdfCompressOptions *options,
    PdfProgressCallback on_progress,
    PdfDoneCallback on_done,
    gpointer user_data)
{
    PdfCompressor *c = g_new0(PdfCompressor, 1);
    c->ref_count = 1;
    c->cancellable = g_cancellable_new();
    c->stderr_buf = g_string_new(NULL);
    c->keep_original_if_larger = options ? options->keep_original_if_larger : true;
    c->on_progress = on_progress;
    c->on_done = on_done;
    c->user_data = user_data;

    GFile *f_in = g_file_new_for_path(input_path);
    GFile *f_out = g_file_new_for_path(output_path);
    c->input_path = g_file_get_path(f_in);
    c->output_path = g_file_get_path(f_out);
    g_object_unref(f_in);
    g_object_unref(f_out);

    if (!c->input_path || !c->output_path) {
        fail_async(c, "Некорректный путь к файлу");
        return c;
    }

    GError *err = NULL;
    c->input_size = query_regular_file_size(c->input_path, &err);
    if (c->input_size < 0) {
        fail_async(c, "Ошибка чтения «%s»: %s",
                   c->input_path, err ? err->message : "неизвестная ошибка");
        g_clear_error(&err);
        return c;
    }
    if (c->input_size == 0) {
        fail_async(c, "Входной файл пуст (0 байт)");
        return c;
    }

    char *out_dir = g_path_get_dirname(c->output_path);
    bool dir_ok = g_file_test(out_dir, G_FILE_TEST_IS_DIR);
    if (!dir_ok) {
        fail_async(c, "Каталог для сохранения не существует: «%s»", out_dir);
        g_free(out_dir);
        return c;
    }
    g_free(out_dir);

    if (g_file_test(c->output_path, G_FILE_TEST_IS_DIR)) {
        fail_async(c, "Путь сохранения указывает на каталог, а не на файл");
        return c;
    }

    c->temp_path = make_temp_path_for(c->output_path);

    GPtrArray *argv = build_gs_argv(gs_path, c->input_path, c->temp_path, options);
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    c->proc = g_subprocess_launcher_spawnv(launcher, (const char *const *)argv->pdata, &err);
    g_object_unref(launcher);
    g_ptr_array_unref(argv);

    if (!c->proc) {
        fail_async(c, "Не удалось запустить Ghostscript («%s»): %s",
                   gs_path, err ? err->message : "неизвестная ошибка");
        g_clear_error(&err);
        return c;
    }

    c->stdout_stream = g_data_input_stream_new(g_subprocess_get_stdout_pipe(c->proc));
    g_data_input_stream_read_line_async(
        c->stdout_stream, G_PRIORITY_DEFAULT, c->cancellable,
        on_stdout_line_read, compressor_ref(c));

    c->stderr_stream = g_object_ref(g_subprocess_get_stderr_pipe(c->proc));
    g_input_stream_read_async(
        c->stderr_stream, c->stderr_chunk, sizeof(c->stderr_chunk),
        G_PRIORITY_DEFAULT, c->cancellable,
        on_stderr_chunk_read, compressor_ref(c));

    g_subprocess_wait_async(
        c->proc, c->cancellable,
        on_subprocess_done, compressor_ref(c));

    return c;
}

void pdf_compressor_cancel(PdfCompressor *c) {
    if (!c || c->finished) return;
    c->cancelled = true;
    g_cancellable_cancel(c->cancellable);
    if (c->proc) {
        g_subprocess_force_exit(c->proc);
    }
}

void pdf_compressor_free(PdfCompressor *c) {
    if (!c) return;
    c->freed_by_owner = true;
    if (!c->finished) {
        pdf_compressor_cancel(c);
    }
    compressor_unref(c);
}
