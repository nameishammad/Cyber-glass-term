#include "globe.h"
#include <dirent.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gdk/gdkx.h>
#include <gio/gio.h>
#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>
#include <gtk/gtk.h>
#include <gtk/gtkflowbox.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vte/vte.h>
static GtkWidget *cpu_drawing_area;
static double cpu_usage = 0.0;
static GtkWidget *ram_drawing_area;
static double ram_usage = 0.0;
static GtkWidget *clock_label;
GtkWidget *uptime_label_box;
static GtkWidget *flow;

#define THUMB_SIZE 56

typedef struct {
  char path[1024];
  GtkWidget *image;
  GdkPixbuf *pixbuf;
} ThumbJob;

static gboolean has_ffmpeg = FALSE;
static gboolean has_pdftoppm = FALSE;

static GThreadPool *thumb_pool;

gboolean update_monitors(gpointer data) {
  struct timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);

  long uptime_sec = ts.tv_sec;

  int days = uptime_sec / 86400;
  int hours = (uptime_sec % 86400) / 3600;
  int minutes = (uptime_sec % 3600) / 60;
  int seconds = uptime_sec % 60;

  char uptimebuf[128];

  if (days > 0) {
    snprintf(uptimebuf, sizeof(uptimebuf), " : %dD %02d:%02d:%02d", days, hours,
             minutes, seconds);
  } else {
    snprintf(uptimebuf, sizeof(uptimebuf), " : %02d:%02d:%02d", hours, minutes,
             seconds);
  }

  gtk_label_set_text(GTK_LABEL(uptime_label_box), uptimebuf);

  char swaptext[128], roottext[128], boottext[128];

  return TRUE;
}

static gboolean update_clock(gpointer data) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);

  char buf[64];

  int hour = t->tm_hour % 12;
  if (hour == 0)
    hour = 12;

  snprintf(buf, sizeof(buf), " : %02d:%02d:%02d %s", hour, t->tm_min, t->tm_sec,
           (t->tm_hour >= 12) ? "PM" : "AM");

  gtk_label_set_text(GTK_LABEL(clock_label), buf);

  return TRUE;
}

double get_cpu_usage() {
  static long long prev_idle = 0, prev_total = 0;
  static int first = 1;

  FILE *fp = fopen("/proc/stat", "r");
  if (!fp)
    return 0;

  char line[256];
  fgets(line, sizeof(line), fp);
  fclose(fp);

  long long user, nice, system, idle, iowait, irq, softirq, steal;

  sscanf(line, "cpu %lld %lld %lld %lld %lld %lld %lld %lld", &user, &nice,
         &system, &idle, &iowait, &irq, &softirq, &steal);

  long long idle_time = idle + iowait;
  long long total =
      user + nice + system + idle + iowait + irq + softirq + steal;

  if (first) {
    prev_idle = idle_time;
    prev_total = total;
    first = 0;
    return 0;
  }

  long long diff_idle = idle_time - prev_idle;
  long long diff_total = total - prev_total;

  prev_idle = idle_time;
  prev_total = total;

  if (diff_total == 0)
    return 0;

  return (double)(diff_total - diff_idle) * 100.0 / diff_total;
}

double get_ram_usage() {
  FILE *fp = fopen("/proc/meminfo", "r");
  if (!fp)
    return 0;

  char line[256];
  long total = 0, free_mem = 0, buffers = 0, cached = 0;

  while (fgets(line, sizeof(line), fp)) {
    sscanf(line, "MemTotal: %ld", &total);
    sscanf(line, "MemFree: %ld", &free_mem);
    sscanf(line, "Buffers: %ld", &buffers);
    sscanf(line, "Cached: %ld", &cached);
  }

  fclose(fp);

  long used = total - (free_mem + buffers + cached);
  if (total == 0)
    return 0;

  return (used * 100.0) / total;
}

void cpu_glow_arc(cairo_t *cr, double cx, double cy, double r, double a1,
                  double a2) {

  for (int i = 8; i >= 1; i--) {
    cairo_set_line_width(cr, i * 2);
    cairo_set_source_rgba(cr, 0.2, 0.6, 1.0, 0.02); // BLUE glow
    cairo_arc(cr, cx, cy, r, a1, a2);
    cairo_stroke(cr);
  }

  cairo_set_line_width(cr, 4);
  cairo_set_source_rgb(cr, 0, 1, 0);
  cairo_arc(cr, cx, cy, r, a1, a2);
  cairo_stroke(cr);
}

static gboolean on_cpu_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {

  GtkAllocation a;
  gtk_widget_get_allocation(widget, &a);

  double cx = a.width / 2.0;
  double cy = a.height / 2.0;
  double r = (a.width < a.height ? a.width : a.height) / 3.0;

  /* background */
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_paint(cr);

  double angle = (cpu_usage / 100.0) * 2 * M_PI;

  /* base ring */
  cairo_set_line_width(cr, 10);
  cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
  cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
  cairo_stroke(cr);

  /* glow arc */
  cpu_glow_arc(cr, cx, cy, r, -M_PI / 2, -M_PI / 2 + angle);

  /* end dot */
  double dx = cx + r * cos(-M_PI / 2 + angle);
  double dy = cy + r * sin(-M_PI / 2 + angle);

  cairo_set_source_rgb(cr, 0, 1, 0);
  cairo_arc(cr, dx, dy, 3, 0, 2 * M_PI);
  cairo_fill(cr);

  /* -------- TEXT -------- */
  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);

  cairo_text_extents_t ext;

  /* RAM label */
  cairo_set_font_size(cr, 16);
  // cairo_set_source_rgb(cr, 0.2, 1.6, 1.0);
  cairo_set_source_rgb(cr, 0, 1, 0);
  cairo_text_extents(cr, "CPU", &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy - 25);
  // cairo_show_text(cr, "CPU");

  char val[32];
  snprintf(val, sizeof(val), "%.0f%%", cpu_usage);

  cairo_set_font_size(cr, 26);
  cairo_text_extents(cr, val, &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy + 10);
  cairo_show_text(cr, val);

  /* usage text */
  cairo_set_font_size(cr, 12);
  cairo_text_extents(cr, "CPU", &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy + 35);

  return FALSE;
}

static gboolean update_cpu(gpointer data) {
  cpu_usage = get_cpu_usage();
  gtk_widget_queue_draw(cpu_drawing_area);
  return TRUE;
}

void glow_arc(cairo_t *cr, double cx, double cy, double r, double a1,
              double a2) {

  for (int i = 8; i >= 1; i--) {
    cairo_set_line_width(cr, i * 2);
    cairo_set_source_rgba(cr, 0.2, 0.6, 1.0, 0.02); // BLUE glow
    cairo_arc(cr, cx, cy, r, a1, a2);
    cairo_stroke(cr);
  }

  cairo_set_line_width(cr, 4);
  cairo_set_source_rgb(cr, 0.2, 1.6, 1.0);
  cairo_arc(cr, cx, cy, r, a1, a2);
  cairo_stroke(cr);
}

gboolean on_ram_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
  GtkAllocation a;
  gtk_widget_get_allocation(widget, &a);

  double cx = a.width / 2.0;
  double cy = a.height / 2.0;
  double r = (a.width < a.height ? a.width : a.height) / 3.0;

  /* background */
  cairo_set_source_rgb(cr, 0, 0, 0);
  cairo_paint(cr);

  double angle = (ram_usage / 100.0) * 2 * M_PI;

  /* base ring */
  cairo_set_line_width(cr, 10);
  cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
  cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
  cairo_stroke(cr);

  /* glow arc */
  glow_arc(cr, cx, cy, r, -M_PI / 2, -M_PI / 2 + angle);

  /* end dot */
  double dx = cx + r * cos(-M_PI / 2 + angle);
  double dy = cy + r * sin(-M_PI / 2 + angle);

  cairo_set_source_rgb(cr, 0.2, 1.6, 1.0);
  cairo_arc(cr, dx, dy, 3, 0, 2 * M_PI);
  cairo_fill(cr);

  /* -------- TEXT -------- */
  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);

  cairo_text_extents_t ext;

  /* RAM label */
  cairo_set_font_size(cr, 16);
  cairo_set_source_rgb(cr, 0.2, 1.6, 1.0);
  cairo_text_extents(cr, "RAM", &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy - 25);
  // cairo_show_text(cr, "RAM");

  char val[32];
  snprintf(val, sizeof(val), "%.0f%%", ram_usage);

  cairo_set_font_size(cr, 26);
  cairo_text_extents(cr, val, &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy + 10);
  cairo_show_text(cr, val);

  /* usage text */
  cairo_set_font_size(cr, 12);
  cairo_text_extents(cr, "USAGE", &ext);
  cairo_move_to(cr, cx - ext.width / 2, cy + 35);

  return FALSE;
}

gboolean update_ram(gpointer data) {
  ram_usage = get_ram_usage();
  gtk_widget_queue_draw(ram_drawing_area);
  return TRUE;
}

static GtkWidget *net_drawing_area;
gboolean fm_active = FALSE;
static GtkWidget *path_entry_global = NULL;

static char current_path[1024] = ".";
static volatile gboolean cancel_loading = FALSE;
static char last_path[1024] = "";
static char forward_path[1024] = "";
static gboolean show_hidden = FALSE;

static volatile guint dir_load_generation = 0;

static char *get_icon(const char *fullpath) {
  gchar *type = g_content_type_guess(fullpath, NULL, 0, NULL);
  GIcon *icon = g_content_type_get_icon(type);
  g_free(type);

  char *result = NULL;

  if (G_IS_THEMED_ICON(icon)) {
    const char *const *names = g_themed_icon_get_names(G_THEMED_ICON(icon));
    GtkIconTheme *theme = gtk_icon_theme_get_default();

    for (int i = 0; names && names[i]; i++) {
      if (gtk_icon_theme_has_icon(theme, names[i])) {
        result = g_strdup(names[i]);
        break;
      }
    }
  }
  g_object_unref(icon);

  /* Fallback */
  if (!result)
    result = g_strdup("text-x-generic");

  return result;
}

static gchar *thumbnail_cache_path(const gchar *uri) {
  gchar *md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);

  gchar *dir =
      g_build_filename(g_get_user_cache_dir(), "thumbnails", "normal", NULL);

  g_mkdir_with_parents(dir, 0700);

  gchar *file = g_strdup_printf("%s.png", md5);

  gchar *full = g_build_filename(dir, file, NULL);

  g_free(md5);
  g_free(dir);
  g_free(file);

  return full;
}

static GdkPixbuf *load_thumbnail_cache(const char *uri) {
  gchar *p = thumbnail_cache_path(uri);

  GdkPixbuf *pb = NULL;

  if (g_file_test(p, G_FILE_TEST_EXISTS))
    pb = gdk_pixbuf_new_from_file(p, NULL);

  g_free(p);

  return pb;
}

static void save_thumbnail_cache(const char *uri, GdkPixbuf *pb) {
  gchar *p = thumbnail_cache_path(uri);

  GError *err = NULL;
  gboolean ok = gdk_pixbuf_save(pb, p, "png", &err, NULL);

  if (!ok) {
    fprintf(stderr, "[THUMB] FAILED to save cache '%s': %s\n", p,
            err ? err->message : "unknown error");
    if (err)
      g_error_free(err);
  } else {
    fprintf(stderr, "[THUMB] saved cache -> %s\n", p);
  }

  g_free(p);
}

static GdkPixbuf *make_image_thumbnail(const char *path) {

  GError *err = NULL;

  GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, THUMB_SIZE,
                                                    THUMB_SIZE, TRUE, &err);

  if (err) {
    fprintf(stderr, "[THUMB] FAILED to decode '%s': %s\n", path, err->message);
    g_error_free(err);
    return NULL;
  }

  return pb;
}

static GdkPixbuf *make_pdf_thumbnail(const char *path) {
  if (!has_pdftoppm)
    return NULL;

  gchar *prefix = NULL;
  gint fd = g_file_open_tmp("pdfthumbXXXXXX", &prefix, NULL);
  if (fd < 0)
    return NULL;
  close(fd);
  unlink(prefix);

  char size_str[16];
  snprintf(size_str, sizeof(size_str), "%d", THUMB_SIZE);

  gchar *argv[] = {"pdftoppm",  "-png",   "-f",          "1",    "-singlefile",
                   "-scale-to", size_str, (gchar *)path, prefix, NULL};

  GError *err = NULL;
  gint exit_status = 0;
  gboolean ok = g_spawn_sync(NULL, argv, NULL,
                             G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                                 G_SPAWN_STDERR_TO_DEV_NULL,
                             NULL, NULL, NULL, NULL, &exit_status, &err);

  if (!ok) {
    fprintf(stderr, "[THUMB] pdftoppm failed for '%s': %s\n", path,
            err ? err->message : "unknown error");
    if (err)
      g_error_free(err);
  }

  gchar *outpng = g_strdup_printf("%s.png", prefix);
  GdkPixbuf *pb = NULL;

  if (g_file_test(outpng, G_FILE_TEST_EXISTS))
    pb = gdk_pixbuf_new_from_file_at_scale(outpng, THUMB_SIZE, THUMB_SIZE, TRUE,
                                           NULL);
  else
    fprintf(stderr, "[THUMB] pdftoppm produced no output for '%s'\n", path);

  unlink(outpng);
  g_free(outpng);
  g_free(prefix);

  return pb;
}

/* Generates a thumbnail from a video's first-second frame using 'ffmpeg'.
 *   Runs on a worker thread - g_spawn_sync is fine here. */
static GdkPixbuf *make_video_thumbnail(const char *path) {
  if (!has_ffmpeg)
    return NULL;

  gchar *outpng = NULL;
  gint fd = g_file_open_tmp("vidthumbXXXXXX.png", &outpng, NULL);
  if (fd < 0)
    return NULL;
  close(fd);

  char size_filter[32];
  snprintf(size_filter, sizeof(size_filter), "scale=%d:-1", THUMB_SIZE);

  gchar *argv[] = {"ffmpeg",    "-nostdin", "-threads", "1", "-y", "-ss", "00:00:01",  "-i",   (gchar *)path,
                   "-frames:v", "1",  "-vf", size_filter, outpng, NULL};

  GError *err = NULL;
  gint exit_status = 0;
  gboolean ok = g_spawn_sync(NULL, argv, NULL,
                             G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                                 G_SPAWN_STDERR_TO_DEV_NULL,
                             NULL, NULL, NULL, NULL, &exit_status, &err);

  if (!ok) {
    fprintf(stderr, "[THUMB] ffmpeg failed for '%s': %s\n", path,
            err ? err->message : "unknown error");
    if (err)
      g_error_free(err);
  }

  GdkPixbuf *pb = NULL;

  if (g_file_test(outpng, G_FILE_TEST_EXISTS))
    pb = gdk_pixbuf_new_from_file_at_scale(outpng, THUMB_SIZE, THUMB_SIZE, TRUE,
                                           NULL);
  else
    fprintf(stderr, "[THUMB] ffmpeg produced no frame for '%s'\n", path);

  unlink(outpng);
  g_free(outpng);

  return pb;
}

/* Extracts embedded cover/album art from an audio file using 'ffmpeg'.
 *   Not every audio file has embedded art -- in that case this simply
 *   produces no output file and we fall back to the generic icon. */
static GdkPixbuf *make_audio_thumbnail(const char *path) {
  if (!has_ffmpeg)
    return NULL;

  gchar *outpng = NULL;
  gint fd = g_file_open_tmp("audiothumbXXXXXX.png", &outpng, NULL);
  if (fd < 0)
    return NULL;
  close(fd);

  char size_filter[32];
  snprintf(size_filter, sizeof(size_filter), "scale=%d:-1", THUMB_SIZE);

  gchar *argv[] = {"ffmpeg",    "-nostdin", "-threads", "1", "-y", "-i", (gchar *)path, "-an", "-vf",
                   size_filter, "-frames:v", "1",  outpng,        NULL};

  GError *err = NULL;
  gint exit_status = 0;
  gboolean ok = g_spawn_sync(NULL, argv, NULL,
                             G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                                 G_SPAWN_STDERR_TO_DEV_NULL,
                             NULL, NULL, NULL, NULL, &exit_status, &err);

  if (!ok) {
    fprintf(stderr, "[THUMB] ffmpeg (audio cover) failed for '%s': %s\n", path,
            err ? err->message : "unknown error");
    if (err)
      g_error_free(err);
  }

  GdkPixbuf *pb = NULL;

  if (g_file_test(outpng, G_FILE_TEST_EXISTS))
    pb = gdk_pixbuf_new_from_file_at_scale(outpng, THUMB_SIZE, THUMB_SIZE, TRUE,
                                           NULL);
  else
    fprintf(stderr, "[THUMB] no embedded cover art for '%s'\n", path);

  unlink(outpng);
  g_free(outpng);

  return pb;
}

static gboolean path_has_ext(const char *path, const char *ext) {
  size_t plen = strlen(path);
  size_t elen = strlen(ext);
  if (plen < elen)
    return FALSE;
  return strcasecmp(path + (plen - elen), ext) == 0;
}

static const char *video_exts[] = {".mp4", ".mkv", ".webm", ".avi", ".mov",
                                   ".flv", ".wmv", ".m4v",  ".3gp", NULL};

static const char *audio_exts[] = {".mp3",  ".flac", ".m4a", ".aac",  ".ogg",
                                   ".opus", ".wav",  ".wma", ".aiff", NULL};

static const char *image_exts[] = {".png", ".jpg", ".jpeg", ".svg",
                                   ".gif", ".bmp", ".webp", ".tiff",
                                   ".tif", ".ico", NULL};

typedef enum {
  KIND_NONE,
  KIND_IMAGE,
  KIND_VIDEO,
  KIND_AUDIO,
  KIND_PDF
} FileKind;

static FileKind detect_kind_by_magic(const guchar *b, gsize len) {
  if (len >= 4 && b[0] == 0x1A && b[1] == 0x45 && b[2] == 0xDF && b[3] == 0xA3)
    return KIND_VIDEO; /* EBML header: Matroska (.mkv) / WebM (.webm) */

  if (len >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G')
    return KIND_IMAGE; /* PNG */

  if (len >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
    return KIND_IMAGE; /* JPEG */

  if (len >= 6 && memcmp(b, "GIF87a", 6) == 0)
    return KIND_IMAGE;
  if (len >= 6 && memcmp(b, "GIF89a", 6) == 0)
    return KIND_IMAGE;

  if (len >= 4 && memcmp(b, "%PDF", 4) == 0)
    return KIND_PDF;

  if (len >= 12 && memcmp(b, "RIFF", 4) == 0) {
    if (memcmp(b + 8, "WAVE", 4) == 0)
      return KIND_AUDIO;
    if (memcmp(b + 8, "AVI ", 4) == 0)
      return KIND_VIDEO;
    if (memcmp(b + 8, "WEBP", 4) == 0)
      return KIND_IMAGE;
  }

  if (len >= 3 && memcmp(b, "ID3", 3) == 0)
    return KIND_AUDIO; /* MP3 with ID3 tag */
  if (len >= 2 && b[0] == 0xFF && (b[1] & 0xE0) == 0xE0)
    return KIND_AUDIO; /* MP3 frame sync, no ID3 tag */

  if (len >= 12 && memcmp(b + 4, "ftyp", 4) == 0)
    return KIND_VIDEO; /* MP4 / MOV / M4V family */

  return KIND_NONE;
}

static FileKind detect_file_kind(const char *path) {
  for (int i = 0; image_exts[i]; i++)
    if (path_has_ext(path, image_exts[i]))
      return KIND_IMAGE;

  for (int i = 0; video_exts[i]; i++)
    if (path_has_ext(path, video_exts[i]))
      return KIND_VIDEO;

  for (int i = 0; audio_exts[i]; i++)
    if (path_has_ext(path, audio_exts[i]))
      return KIND_AUDIO;

  if (path_has_ext(path, ".pdf"))
    return KIND_PDF;

  /* Unknown / missing extension -> fall back to content sniffing.
   * Pass NULL as the filename hint so a wrong/missing extension can't
   * bias the guess - only the actual file bytes decide. */
  gboolean uncertain = FALSE;
  gsize len = 0;
  gchar buffer[8192];

  FILE *fp = fopen(path, "rb");
  if (fp) {
    len = fread(buffer, 1, sizeof(buffer), fp);
    fclose(fp);
  }

  gchar *ctype =
      g_content_type_guess(NULL, (const guchar *)buffer, len, &uncertain);

  FileKind kind = KIND_NONE;

  if (ctype) {
    if (g_str_has_prefix(ctype, "image/"))
      kind = KIND_IMAGE;
    else if (g_str_has_prefix(ctype, "video/"))
      kind = KIND_VIDEO;
    else if (g_str_has_prefix(ctype, "audio/"))
      kind = KIND_AUDIO;
    else if (g_strcmp0(ctype, "application/pdf") == 0)
      kind = KIND_PDF;

    g_free(ctype);
  }

  /* GLib's heuristic came back empty/ambiguous - fall back to our own
   * direct magic-byte check before giving up entirely. */
  if (kind == KIND_NONE)
    kind = detect_kind_by_magic((const guchar *)buffer, len);

  if (kind == KIND_NONE)
    fprintf(stderr,
            "[THUMB] skip (no ext match, content-sniff inconclusive) '%s'\n",
            path);

  return kind;
}

static GdkPixbuf *generate_thumbnail(const char *path) {
  switch (detect_file_kind(path)) {
  case KIND_IMAGE:
    return make_image_thumbnail(path);
  case KIND_VIDEO:
    return make_video_thumbnail(path);
  case KIND_AUDIO:
    return make_audio_thumbnail(path);
  case KIND_PDF:
    return make_pdf_thumbnail(path);
  default:
    return NULL;
  }
}

static gboolean apply_thumb(gpointer data) {
  ThumbJob *job = data;

  if (job->image)
    g_object_remove_weak_pointer(G_OBJECT(job->image), (gpointer *)&job->image);

  if (job->image && job->pixbuf) {
    int w = gdk_pixbuf_get_width(job->pixbuf);
    int h = gdk_pixbuf_get_height(job->pixbuf);

    double scale = (double)THUMB_SIZE / MAX(w, h);

    int new_w = (int)(w * scale);
    int new_h = (int)(h * scale);

    GdkPixbuf *scaled =
        gdk_pixbuf_scale_simple(job->pixbuf, new_w, new_h, GDK_INTERP_BILINEAR);

    gtk_image_set_from_pixbuf(GTK_IMAGE(job->image), scaled);

    g_object_unref(scaled);
  }

  if (job->pixbuf)
    g_object_unref(job->pixbuf);

  g_free(job);

  return FALSE;
}

/* Runs on a WORKER thread - must NEVER touch GTK widgets directly */
static void thumbnail_worker(gpointer data, gpointer user) {

  ThumbJob *job = data;

  /* FIFO/socket kholne se thread atak jata hai */
  if (!g_file_test(job->path, G_FILE_TEST_IS_REGULAR)) {
    g_idle_add(apply_thumb, job);
    return;
  }

  gchar *uri = g_filename_to_uri(job->path, NULL, NULL);

  if (!uri) {
    fprintf(stderr, "[THUMB] could not build URI for '%s'\n", job->path);
  }

  GdkPixbuf *pb = NULL;

  pb = load_thumbnail_cache(uri);

  if (pb)
    fprintf(stderr, "[THUMB] cache HIT for %s\n", job->path);
  else
    fprintf(stderr, "[THUMB] cache MISS for %s -- generating\n", job->path);

  if (!pb) {

    pb = generate_thumbnail(job->path);

    if (pb)
      save_thumbnail_cache(uri, pb);
    else
      fprintf(stderr, "[THUMB] could not generate thumbnail for %s\n",
              job->path);
  }

  job->pixbuf = pb;
  g_idle_add(apply_thumb, job);

  g_free(uri);
}

/* ---------------- SHORT NAME ---------------- */
static void short_name(const char *name, char *out, size_t size) {
  int max = 10;

  if (strlen(name) <= max)
    snprintf(out, size, "%s", name);
  else
    snprintf(out, size, "%.*s.", max, name);
}

/* ---------------- LOAD DIRECTORY (FORWARD DECL) ---------------- */
static void load_dir(const char *path);

/* ---------------- OPEN ITEM ---------------- */
static void open_item(const char *path) {
  struct stat st;

  if (stat(path, &st) != 0)
    return;

  if (S_ISDIR(st.st_mode)) {
    load_dir(path);
  } else {
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "xdg-open \"%s\" &", path);
    system(cmd);
  }
}

static void clear_flowbox() {
  GList *children = gtk_container_get_children(GTK_CONTAINER(flow));

  for (GList *i = children; i != NULL; i = i->next)
    gtk_widget_destroy(GTK_WIDGET(i->data));

  g_list_free(children);
}

/* ---------------- ITEM STRUCT ---------------- */
typedef struct {
  char name[256];
  char full[1024];
  int is_dir;
} Item;

/* folders first */
static int sort_items(const void *a, const void *b) {
  const Item *ia = a;
  const Item *ib = b;

  if (ia->is_dir != ib->is_dir)
    return ib->is_dir - ia->is_dir;

  return strcasecmp(ia->name, ib->name);
}

static void on_path_activate(GtkEntry *entry, gpointer data) {
  const char *text = gtk_entry_get_text(entry);
  load_dir(text);
}

typedef struct {
  char resolved[1024];
  Item *items;
  size_t count;
  guint generation; /* dir_load_generation value captured at scan start */
} ScanResult;

typedef struct {
  char path[1024];
  guint generation;
} ScanJob;

static GThreadPool *scan_pool;

/* populate_batch state - only ever touched on the main thread */
static Item *populate_items = NULL;
static size_t populate_count = 0;
static size_t populate_index = 0;
static guint populate_generation = 0;

static gboolean populate_batch(gpointer data) {
  /* A newer load_dir() started while we were still inserting -
   *     abandon this batch entirely. */
  if (populate_generation != dir_load_generation) {
    free(populate_items);
    populate_items = NULL;
    return FALSE; /* stop this idle source */
  }

  size_t end = populate_index + 60; /* items per UI batch */
  if (end > populate_count)
    end = populate_count;

  for (; populate_index < end; populate_index++) {
    Item *it = &populate_items[populate_index];

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_size_request(box, THUMB_SIZE + 16, -1);

    GtkWidget *icon;

    if (it->is_dir) {

      const char *folder_icon = "folder";

      if (g_strcmp0(it->name, "Desktop") == 0)
        folder_icon = "folder-desktop";

      else if (g_strcmp0(it->name, "Documents") == 0)
        folder_icon = "folder-documents";

      else if (g_strcmp0(it->name, "Downloads") == 0)
        folder_icon = "folder-download";

      else if (g_strcmp0(it->name, "Pictures") == 0)
        folder_icon = "folder-pictures";

      else if (g_strcmp0(it->name, "Music") == 0)
        folder_icon = "folder-music";

      else if (g_strcmp0(it->name, "Videos") == 0)
        folder_icon = "folder-videos";

      icon = gtk_image_new_from_icon_name(folder_icon, GTK_ICON_SIZE_DIALOG);

    } else {

      char *icon_name = get_icon(it->full);

      icon = gtk_image_new_from_icon_name(icon_name, GTK_ICON_SIZE_DIALOG);

      g_free(icon_name);
    }

    gtk_widget_set_size_request(icon, -1, THUMB_SIZE);

    char shortn[64];
    short_name(it->name, shortn, sizeof(shortn));

    GtkWidget *label = gtk_label_new(shortn);

    gtk_box_pack_start(GTK_BOX(box), icon, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);

    GtkWidget *child = gtk_flow_box_child_new();
    gtk_container_add(GTK_CONTAINER(child), box);

    /* items ko sirf apna natural size lene do, row ki poori height
     * fill na karein - warna kam files hone par bara gap aa jata hai */
    gtk_widget_set_valign(child, GTK_ALIGN_START);
    gtk_widget_set_halign(child, GTK_ALIGN_START);

    g_object_set_data_full(G_OBJECT(child), "fullpath", g_strdup(it->full),
                           g_free);

    gtk_flow_box_insert(GTK_FLOW_BOX(flow), child, -1);
    gtk_widget_show_all(child);

    if (!it->is_dir) {
      ThumbJob *job = g_malloc0(sizeof(ThumbJob));
      strcpy(job->path, it->full);
      job->image = icon;
      g_object_add_weak_pointer(G_OBJECT(icon), (gpointer *)&job->image);
      g_thread_pool_push(thumb_pool, job, NULL);
    }
  }

  if (populate_index >= populate_count) {
    /* done - select first item so keyboard nav works immediately */
    if (populate_count > 0) {
      GtkFlowBoxChild *first =
          gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), 0);
      if (first) {
        gtk_flow_box_select_child(GTK_FLOW_BOX(flow), first);
        // gtk_widget_grab_focus(GTK_WIDGET(first));
      }
    }

    free(populate_items);
    populate_items = NULL;
    return FALSE; /* stop this idle source, we're finished */
  }

  return TRUE; /* keep going next idle cycle */
}

/* Called on MAIN thread via g_idle_add once the scan worker is done. */
static gboolean scan_complete(gpointer data) {
  ScanResult *res = data;

  if (res->generation != dir_load_generation) {
    /* a newer load_dir() superseded this scan while it was running */
    free(res->items);
    g_free(res);
    return FALSE;
  }

  strncpy(current_path, res->resolved, sizeof(current_path) - 1);
  current_path[sizeof(current_path) - 1] = '\0';

  if (path_entry_global)
    gtk_entry_set_text(GTK_ENTRY(path_entry_global), current_path);

  clear_flowbox();

  /* Hand items off to the incremental populate step */
  populate_items = res->items;
  populate_count = res->count;
  populate_index = 0;
  populate_generation = res->generation;

  g_idle_add(populate_batch, NULL);

  g_free(
      res); /* NOTE: do not free res->items here, populate_batch owns it now */
  return FALSE;
}

/* Runs on a WORKER thread - must NEVER touch GTK widgets directly. */
static void scan_worker(gpointer data, gpointer user) {
  ScanJob *job = data;

  char resolved[1024];
  if (realpath(job->path, resolved) == NULL) {
    g_free(job);
    return;
  }

  DIR *dir = opendir(resolved);
  if (!dir) {
    g_free(job);
    return;
  }

  size_t capacity = 512;
  size_t count = 0;
  Item *items = malloc(sizeof(Item) * capacity);

  if (!items) {
    closedir(dir);
    g_free(job);
    return;
  }

  struct dirent *entry;

  while ((entry = readdir(dir))) {

    /* bail out early if a newer scan has already started */
    if (job->generation != dir_load_generation) {
      free(items);
      closedir(dir);
      g_free(job);
      return;
    }

    if (!show_hidden && entry->d_name[0] == '.')
      continue;

    if (count >= capacity) {
      capacity *= 2;
      Item *tmp = realloc(items, sizeof(Item) * capacity);
      if (!tmp) {
        free(items);
        closedir(dir);
        g_free(job);
        return;
      }
      items = tmp;
    }

    char full[1024];
    snprintf(full, sizeof(full), "%s/%s", resolved, entry->d_name);

    struct stat st;
    if (stat(full, &st) != 0)
      continue;

    strncpy(items[count].name, entry->d_name, sizeof(items[count].name) - 1);
    items[count].name[sizeof(items[count].name) - 1] = '\0';

    strncpy(items[count].full, full, sizeof(items[count].full) - 1);
    items[count].full[sizeof(items[count].full) - 1] = '\0';

    items[count].is_dir = S_ISDIR(st.st_mode);

    count++;
  }

  closedir(dir);

  if (job->generation != dir_load_generation) {
    free(items);
    g_free(job);
    return;
  }

  qsort(items, count, sizeof(Item), sort_items);

  ScanResult *res = g_malloc0(sizeof(ScanResult));
  strncpy(res->resolved, resolved, sizeof(res->resolved) - 1);
  res->items = items;
  res->count = count;
  res->generation = job->generation;

  g_idle_add(scan_complete, res);

  g_free(job);
}

/* ---------------- LOAD DIRECTORY (now async / non-blocking) ----------------
 */
static void load_dir(const char *path) {
  /* Cancel any in-flight scan/populate from a previous call by bumping
   *     the generation counter - workers and idle callbacks check this and
   *     quietly stop instead of racing the new load. */
  dir_load_generation++;
  cancel_loading = FALSE;

  strncpy(last_path, current_path, sizeof(last_path) - 1);
  last_path[sizeof(last_path) - 1] = '\0';

  ScanJob *job = g_malloc0(sizeof(ScanJob));
  strncpy(job->path, path, sizeof(job->path) - 1);
  job->generation = dir_load_generation;

  g_thread_pool_push(scan_pool, job, NULL);
}

/* ---------------- OPEN SELECTED (FIXED) ---------------- */
static void open_selected() {

  GList *selected = gtk_flow_box_get_selected_children(GTK_FLOW_BOX(flow));
  if (!selected)
    return;

  GtkFlowBoxChild *child = GTK_FLOW_BOX_CHILD(selected->data);

  const char *path = g_object_get_data(G_OBJECT(child), "fullpath");

  if (path)
    open_item(path);

  g_list_free(selected);
}

/* ---------------- BACK (FIXED SAFE) ---------------- */
static void go_back(GtkWidget *btn, gpointer data) {

  char tmp[1024];

  if (realpath(current_path, tmp) == NULL)
    return;

  if (strcmp(tmp, "/") == 0) {
    load_dir("/");
    return;
  }

  char *last = strrchr(tmp, '/');

  if (last) {
    if (last == tmp) {
      load_dir("/");
    } else {
      *last = '\0';
      strncpy(forward_path, current_path, sizeof(forward_path));
      forward_path[sizeof(forward_path) - 1] = '\0';
      load_dir(tmp);
    }
  }
}

static void load_dir_forward() {
  if (forward_path[0] != '\0')
    load_dir(forward_path);
}

gboolean shift_active = FALSE;
gboolean caps_active = FALSE;
gboolean ctrl_active = FALSE;
gboolean alt_active = FALSE;

#define GRAPH_POINTS 200

static double rx_graph[GRAPH_POINTS];
static double tx_graph[GRAPH_POINTS];

static unsigned long long last_rx = 0;
static unsigned long long last_tx = 0;

static int get_net_stats(unsigned long long *rx, unsigned long long *tx) {
  FILE *f = fopen("/proc/net/dev", "r");
  if (!f)
    return 0;

  char line[512];

  *rx = 0;
  *tx = 0;

  // skip first 2 header lines
  fgets(line, sizeof(line), f);
  fgets(line, sizeof(line), f);

  while (fgets(line, sizeof(line), f)) {
    char iface[64];
    unsigned long long rbytes, tbytes;

    sscanf(line, "%63[^:]: %llu %*u %*u %*u %*u %*u %*u %*u %llu", iface,
           &rbytes, &tbytes);

    // sum all interfaces
    *rx += rbytes;
    *tx += tbytes;
  }

  fclose(f);
  return 1;
}

static void shift_graph(double *graph, double value) {
  memmove(graph, graph + 1, sizeof(double) * (GRAPH_POINTS - 1));
  graph[GRAPH_POINTS - 1] = value;
}

static gboolean update_network(gpointer data) {
  unsigned long long rx, tx;

  if (!get_net_stats(&rx, &tx))
    return TRUE;

  if (last_rx == 0) {
    last_rx = rx;
    last_tx = tx;
    return TRUE;
  }

  double rx_speed = (double)(rx - last_rx) / 1024.0;
  double tx_speed = (double)(tx - last_tx) / 1024.0;

  last_rx = rx;
  last_tx = tx;

  shift_graph(rx_graph, rx_speed);
  shift_graph(tx_graph, tx_speed);

  gtk_widget_queue_draw(net_drawing_area);

  return TRUE;
}

static void draw_graph(cairo_t *cr, double *graph, int x, int y, int w, int h) {
  double max = 1;

  for (int i = 0; i < GRAPH_POINTS; i++)
    if (graph[i] > max)
      max = graph[i];

  cairo_move_to(cr, x, y + h);

  for (int i = 0; i < GRAPH_POINTS; i++) {
    double px = x + ((double)i / GRAPH_POINTS) * w;
    double py = y + h - (graph[i] / max) * h;
    cairo_line_to(cr, px, py);
  }

  cairo_stroke(cr);
}

static gboolean on_net_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
  GtkAllocation a;
  gtk_widget_get_allocation(widget, &a);

  int w = a.width;
  int h = a.height;

  /* ===== BACKGROUND ===== */
  cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, h);

  cairo_pattern_add_color_stop_rgba(bg, 0.0, 0.02, 0.03, 0.05, 0.98);
  cairo_pattern_add_color_stop_rgba(bg, 0.5, 0.02, 0.08, 0.06, 0.92);
  cairo_pattern_add_color_stop_rgba(bg, 1.0, 0.01, 0.02, 0.03, 0.98);

  cairo_rectangle(cr, 0, 0, w, h);
  cairo_set_source(cr, bg);
  cairo_fill(cr);
  cairo_pattern_destroy(bg);

  /* ===== VIGNETTE ===== */
  cairo_pattern_t *v =
      cairo_pattern_create_radial(w / 2, h / 2, 50, w / 2, h / 2, w);

  cairo_pattern_add_color_stop_rgba(v, 0.0, 0, 0, 0, 0.0);
  cairo_pattern_add_color_stop_rgba(v, 1.0, 0, 0, 0, 0.65);

  cairo_rectangle(cr, 0, 0, w, h);
  cairo_set_source(cr, v);
  cairo_fill(cr);
  cairo_pattern_destroy(v);

  /* ===== BORDER ===== */
  cairo_set_source_rgba(cr, 0, 1, 0.5, 0.35);
  cairo_set_line_width(cr, 2);
  cairo_rectangle(cr, 1, 1, w - 2, h - 2);
  cairo_stroke(cr);

  /* ===== TITLE ===== */
  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);

  cairo_set_font_size(cr, 14);
  cairo_set_source_rgb(cr, 0, 1, 0.7);

  cairo_move_to(cr, 15, 22);
  cairo_show_text(cr, "NETWORK ANALYZER");

  /* ===== RX/TX TEXT ===== */

  char buf[128];

  cairo_set_font_size(cr, 12);

  /* RX */
  cairo_set_source_rgb(cr, 0.2, 1.0, 0.6);
  snprintf(buf, sizeof(buf), "RX  %.1f KB/s", rx_graph[GRAPH_POINTS - 1]);
  cairo_move_to(cr, 20, 45);
  cairo_show_text(cr, buf);

  /* TX */
  cairo_set_source_rgb(cr, 0.3, 0.8, 1.0);
  snprintf(buf, sizeof(buf), "TX  %.1f KB/s", tx_graph[GRAPH_POINTS - 1]);
  cairo_move_to(cr, 20, 62);
  cairo_show_text(cr, buf);

  /* =======================================================
   *      SINGLE GRAPH AREA
   * ======================================================= */

  int gx = 20;
  int gy = 70;
  int gw = w - 40;
  int gh = h - 90;

  /* Grid */

  cairo_set_line_width(cr, 1);

  cairo_set_source_rgba(cr, 0, 1, 0.4, 0.08);

  for (int x = gx; x <= gx + gw; x += 30) {
    cairo_move_to(cr, x, gy);
    cairo_line_to(cr, x, gy + gh);
  }

  for (int y = gy; y <= gy + gh; y += 20) {
    cairo_move_to(cr, gx, y);
    cairo_line_to(cr, gx + gw, y);
  }

  cairo_stroke(cr);

  cairo_set_line_width(cr, 2);

  cairo_set_source_rgba(cr, 0, 1, 0.45, 0.95);
  draw_graph(cr, rx_graph, gx, gy, gw, gh);

  /* TX GRAPH */

  cairo_set_source_rgba(cr, 0.2, 0.7, 1.0, 0.95);
  draw_graph(cr, tx_graph, gx, gy, gw, gh);

  return FALSE;
}

static void run_script1(GtkWidget *btn, gpointer data) {
  system("~/.config/Cyber-glass-term/Processes/monitor &");
}

static void run_script2(GtkWidget *btn, gpointer data) {
  system("~/.config/Cyber-glass-term/network/network &");
}

/* ================= KEYBOARD FUNCTIONS ================= */

void send_text(const char *text);

void on_shift(GtkWidget *btn, gpointer data) {
  shift_active = !shift_active;
  printf("SHIFT=%d\n", shift_active);
}

void on_caps(GtkWidget *btn, gpointer data) { caps_active = !caps_active; }
void on_ctrl(GtkWidget *btn, gpointer data) { ctrl_active = !ctrl_active; }
void on_alt(GtkWidget *btn, gpointer data) { alt_active = !alt_active; }

void on_button(GtkWidget *btn, gpointer data) {
  const char *txt = (const char *)data;

  if (ctrl_active && strlen(txt) == 1) {
    char c = txt[0];

    if (c >= 'a' && c <= 'z') {
      char ctrl_char = c - 'a' + 1;
      char buf[2] = {ctrl_char, '\0'};

      send_text(buf);
      ctrl_active = FALSE;
      return;
    }
  }

  if (strlen(txt) == 1) {
    char c = txt[0];

    if ((caps_active || shift_active) && c >= 'a' && c <= 'z') {
      c -= 32;
    }

    if (shift_active) {
      switch (c) {
      case '1':
        c = '!';
        break;
      case '2':
        c = '@';
        break;
      case '3':
        c = '#';
        break;
      case '4':
        c = '$';
        break;
      case '5':
        c = '%';
        break;
      case '6':
        c = '^';
        break;
      case '7':
        c = '&';
        break;
      case '8':
        c = '*';
        break;
      case '9':
        c = '(';
        break;
      case '0':
        c = ')';
        break;
      case '-':
        c = '_';
        break;
      case '=':
        c = '+';
        break;
      case '[':
        c = '{';
        break;
      case ']':
        c = '}';
        break;
      case ';':
        c = ':';
        break;
      case '\'':
        c = '"';
        break;
      case ',':
        c = '<';
        break;
      case '.':
        c = '>';
        break;
      case '/':
        c = '?';
        break;
      case '\\':
        c = '|';
        break;
      }
    }

    char buf[2] = {c, '\0'};
    send_text(buf);

    if (shift_active)
      shift_active = FALSE;

    return;
  }

  send_text(txt);
}

VteTerminal *global_vte;
GtkWidget *win;

char cfg_shell[128] = "/bin/zsh";
char cfg_font[128] = "Adwaita Mono";
float cfg_opacity = 0.8;

void on_backspace(GtkWidget *btn, gpointer data);

/* ================= CSS ================= */

const char *css =

    "window { background-color: rgba(0,0,0,0.95); }"

    "frame {"
    "  border-radius: 10px;"
    "  margin: 6px;"
    "  padding: 10px;"
    "  background-color: rgba(0, 20, 10, 0.35);"
    "  border: 1px solid rgba(0, 255, 120, 0.25);"
    "}"

    "label {"
    "  color: #00ff88;"
    "  font-family: monospace;"
    "}"
    "#clock_label {"
    "  color: #00ffcc;"
    "  padding: 5px 0px;"
    "  border: 1px solid rgba(0, 255, 200, 0.5);"
    "  border-radius: 10px;"
    "  background-color: rgba(0, 20, 15, 0.35);"
    "  font-size: 15px;"
    "  font-weight: bold;"
    "}"
    "flowbox { background-color: rgba(0,0,0,0.4); }"

    "flowboxchild:selected {"
    "  background-color: rgba(0,255,120,0.15);"
    "  border: 1px solid #00ff88;"
    "  border-radius: 6px;"
    "}"
    "#cpu_card {"
    "  border: 1px solid rgba(0, 255, 120, 0.5);"
    "  border-radius: 12px;"
    "  background-color: rgba(0, 15, 10, 0.25);"
    "  margin: 6px;"
    "}"
    "#uptime_box {"
    "  color: #00ffcc;"
    "  padding: 5px 0px;"
    "  border: 1px solid rgba(0, 255, 200, 0.5);"
    "  border-radius: 10px;"
    "  background-color: rgba(0, 20, 15, 0.35);"
    "  font-size: 15px;"
    "  font-weight: bold;"
    "}"
    "#ram_card, #globe_card, #dna_card {"
    "  border: 1px solid rgba(0, 255, 150, 0.35);"
    "  border-radius: 12px;"
    "  background-color: rgba(0, 15, 10, 0.25);"
    "  margin: 6px;"
    "  padding: 6px;"
    "}"
    "button {"
    "  background-color: rgba(0, 0, 0, 0.95);"
    "  color: #00ffcc;"
    "  border: 1px solid rgba(0,255,200,0.35);"
    "  padding: 4px 4px 4px 4px;"
    "}"

    "button:hover { background-color: rgba(0,255,200,0.25); }"
    "  #keyboard, #kbd_frame {"
    "  background-color: transparent;"
    "  border: none;"
    "}";

/* ================= LOAD CONFIG ================= */

void load_config() {
  FILE *f = fopen("config.conf", "r");
  if (!f)
    return;

  char line[256];
  while (fgets(line, sizeof(line), f)) {
    char key[128], val[128];
    if (sscanf(line, "%127[^=]=%127[^\n]", key, val) == 2) {
      if (strcmp(key, "shell") == 0)
        strncpy(cfg_shell, val, sizeof(cfg_shell));
      if (strcmp(key, "font") == 0)
        strncpy(cfg_font, val, sizeof(cfg_font));
      if (strcmp(key, "opacity") == 0)
        cfg_opacity = atof(val);
    }
  }
  fclose(f);
}

/* ================= EXIT ================= */

void on_child_exit(VteTerminal *vte, gint status, gpointer data) {
  gtk_window_close(GTK_WINDOW(win));
}

/* ================= SHELL ================= */

static void spawn_shell(VteTerminal *vte) {
  char *argv_shell[] = {cfg_shell, NULL};

  vte_terminal_spawn_async(vte, VTE_PTY_DEFAULT, NULL, argv_shell, NULL,
                           G_SPAWN_DEFAULT, NULL, NULL, NULL, -1, NULL, NULL,
                           NULL);
}

// gboolean focus_terminal(gpointer data) {
//   gtk_widget_grab_focus(GTK_WIDGET(global_vte));
//   return FALSE;
// }
gboolean focus_terminal(gpointer data) {
  if (global_vte) {
    gtk_widget_set_can_focus(GTK_WIDGET(global_vte), TRUE);
    gtk_widget_grab_focus(GTK_WIDGET(global_vte));
    gtk_window_set_focus(GTK_WINDOW(win), GTK_WIDGET(global_vte));
  }
  return FALSE;
}

/* ================= SEND TO SHELL ================= */

void send_text(const char *text) {
  vte_terminal_feed_child(global_vte, text, strlen(text));
}

static int flowbox_items_per_row(GtkWidget *flow) {
  GList *children = gtk_container_get_children(GTK_CONTAINER(flow));

  if (!children)
    return 1;

  GtkAllocation first, second;

  GtkFlowBoxChild *c1 = GTK_FLOW_BOX_CHILD(children->data);
  gtk_widget_get_allocation(GTK_WIDGET(c1), &first);

  int count = 1;

  for (GList *l = children->next; l; l = l->next) {

    GtkFlowBoxChild *c = GTK_FLOW_BOX_CHILD(l->data);

    gtk_widget_get_allocation(GTK_WIDGET(c), &second);

    /* same row? */
    if (abs(second.y - first.y) < 5)
      count++;
    else
      break;
  }

  g_list_free(children);

  return count;
}

gboolean on_key_press(GtkWidget *widget, GdkEventKey *event, gpointer data) {

  /* Shift + Q */
  if ((event->keyval == GDK_KEY_q || event->keyval == GDK_KEY_Q) &&
      (event->state & GDK_SHIFT_MASK)) {
    gtk_window_close(GTK_WINDOW(win));
    return TRUE;
  }

  if ((event->state & GDK_CONTROL_MASK) && (event->state & GDK_SHIFT_MASK) &&
      (event->keyval == GDK_KEY_c || event->keyval == GDK_KEY_C)) {

    vte_terminal_copy_clipboard_format(global_vte, VTE_FORMAT_TEXT);
    return TRUE;
  }

  /* Ctrl+Shift+V = Paste */
  if ((event->state & GDK_CONTROL_MASK) && (event->state & GDK_SHIFT_MASK) &&
      (event->keyval == GDK_KEY_v || event->keyval == GDK_KEY_V)) {
    vte_terminal_paste_clipboard(global_vte);
    return TRUE;
  }

  /* CTRL + F toggle file manager */
  if ((event->keyval == GDK_KEY_f || event->keyval == GDK_KEY_F) &&
      (event->state & GDK_CONTROL_MASK)) {

    fm_active = !fm_active;

    if (fm_active) {
      gtk_widget_grab_focus(flow);
    } else {
      gtk_widget_grab_focus(GTK_WIDGET(global_vte));
    }

    printf("File Manager Active = %d\n", fm_active);

    return TRUE;
  }

  if (!fm_active)
    return FALSE;

  if (event->keyval == GDK_KEY_Escape) {
    cancel_loading = TRUE;
    dir_load_generation++;
    return TRUE;
  }

  switch (event->keyval) {
  case GDK_KEY_Right:
  case GDK_KEY_Left:
  case GDK_KEY_Down:
  case GDK_KEY_Up: {
    GList *sel = gtk_flow_box_get_selected_children(GTK_FLOW_BOX(flow));

    GtkFlowBoxChild *child;

    if (!sel) {
      child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), 0);

      if (child) {
        gtk_flow_box_select_child(GTK_FLOW_BOX(flow), child);
        gtk_widget_grab_focus(GTK_WIDGET(child));
      }
      return TRUE;
    }

    child = sel->data;
    g_list_free(sel);

    if (!child)
      return TRUE;

    GList *children = gtk_container_get_children(GTK_CONTAINER(flow));

    int current = gtk_flow_box_child_get_index(child);

    int target = current;

    if (event->keyval == GDK_KEY_Right)
      target++;

    else if (event->keyval == GDK_KEY_Left)
      target--;

    int cols = flowbox_items_per_row(flow);

    if (event->keyval == GDK_KEY_Down)
      target += cols;

    else if (event->keyval == GDK_KEY_Up)
      target -= cols;

    GtkFlowBoxChild *new_child =
        gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(flow), target);

    if (new_child)
      child = new_child;
    else
      child = NULL;

    if (child) {
      gtk_flow_box_unselect_all(GTK_FLOW_BOX(flow));
      gtk_flow_box_select_child(GTK_FLOW_BOX(flow), child);
      gtk_widget_grab_focus(GTK_WIDGET(child));
    }

    g_list_free(children);
    return TRUE;
  }

  case GDK_KEY_Return:
  case GDK_KEY_KP_Enter:
    open_selected();
    return TRUE;

  case GDK_KEY_BackSpace: {
    char tmp[1024];
    strcpy(tmp, current_path);

    char *p = strrchr(tmp, '/');

    if (p) {
      if (p == tmp)
        *(p + 1) = 0;
      else
        *p = 0;
    } else {
      strcpy(tmp, ".");
    }

    load_dir(tmp);
    return TRUE;
  }

  case GDK_KEY_h:
  case GDK_KEY_H:
    show_hidden = !show_hidden;
    load_dir(current_path);
    return TRUE;

  case GDK_KEY_r:
  case GDK_KEY_R:
    load_dir(current_path);
    return TRUE;
  }

  return FALSE;
}

static gboolean on_flow_click(GtkWidget *widget, GdkEventButton *event,
                              gpointer data) {
  if (event->type == GDK_2BUTTON_PRESS) {
    GtkFlowBoxChild *child =
        gtk_flow_box_get_child_at_pos(GTK_FLOW_BOX(widget), event->x, event->y);

    if (child) {
      const char *path = g_object_get_data(G_OBJECT(child), "fullpath");

      if (path)
        open_item(path);
    }
    return TRUE;
  }
  return FALSE;
}

/* ================= INPUT ================= */

void on_backspace(GtkWidget *btn, gpointer data) { send_text("\x7f"); }

/* ================= TERMINAL STYLE ================= */

void apply_style(VteTerminal *t) {
  PangoFontDescription *d = pango_font_description_from_string(cfg_font);
  vte_terminal_set_font(t, d);
  vte_terminal_set_cursor_blink_mode(t, VTE_CURSOR_BLINK_ON);
  vte_terminal_set_scrollback_lines(t, 8000);

  pango_font_description_free(d);

  /* ===== DARK + NEON TERMINAL THEME ===== */

  GdkRGBA bg;
  gdk_rgba_parse(&bg, "#05080a"); // dark background

  GdkRGBA fg;
  gdk_rgba_parse(&fg, "#00ffcc"); // neon text

  GdkRGBA palette[16];

  gdk_rgba_parse(&palette[0], "#0d0d0d"); // black
  gdk_rgba_parse(&palette[1], "#ff5555"); // red
  gdk_rgba_parse(&palette[2], "#50fa7b"); // green
  gdk_rgba_parse(&palette[3], "#f1fa8c"); // yellow
  gdk_rgba_parse(&palette[4], "#8be9fd"); // blue
  gdk_rgba_parse(&palette[5], "#ff79c6"); // magenta
  gdk_rgba_parse(&palette[6], "#8be9fd"); // cyan
  gdk_rgba_parse(&palette[7], "#bbbbbb"); // light gray

  /* bright variants */
  gdk_rgba_parse(&palette[8], "#44475a");
  gdk_rgba_parse(&palette[9], "#ff6e6e");
  gdk_rgba_parse(&palette[10], "#69ff94");
  gdk_rgba_parse(&palette[11], "#ffffa5");
  gdk_rgba_parse(&palette[12], "#d6acff");
  gdk_rgba_parse(&palette[13], "#ff92df");
  gdk_rgba_parse(&palette[14], "#a4ffff");
  gdk_rgba_parse(&palette[15], "#ffffff");

  vte_terminal_set_colors(t, &fg, &bg, palette, 16);
}

/* ================= MAIN ================= */

int main(int argc, char *argv[]) {
  gtk_init(&argc, &argv);

  {
    gchar *ff = g_find_program_in_path("ffmpeg");
    gchar *pp = g_find_program_in_path("pdftoppm");
    has_ffmpeg = (ff != NULL);
    has_pdftoppm = (pp != NULL);
    g_free(ff);
    g_free(pp);

    if (!has_ffmpeg)
      fprintf(
          stderr,
          "[THUMB] 'ffmpeg' not found on PATH -- video thumbnails disabled. "
          "Install it (e.g. 'sudo pacman -S ffmpeg' / 'sudo apt install "
          "ffmpeg') to enable them.\n");
    if (!has_pdftoppm)
      fprintf(
          stderr,
          "[THUMB] 'pdftoppm' not found on PATH -- PDF thumbnails disabled. "
          "Install poppler-utils (e.g. 'sudo pacman -S poppler' / 'sudo apt "
          "install poppler-utils') to enable them.\n");
  }

  thumb_pool = g_thread_pool_new(thumbnail_worker, NULL, 1, FALSE, NULL);
  scan_pool = g_thread_pool_new(scan_worker, NULL, 1, FALSE, NULL);

  load_config();

  GtkCssProvider *p = gtk_css_provider_new();
  gtk_css_provider_load_from_data(p, css, -1, NULL);

  gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
                                            GTK_STYLE_PROVIDER(p),
                                            GTK_STYLE_PROVIDER_PRIORITY_USER);

  win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(win), "CYBER GLASS TERM");
  gtk_window_set_default_size(GTK_WINDOW(win), 1400, 900);
  gtk_widget_set_opacity(win, cfg_opacity);

  gtk_widget_add_events(win, GDK_KEY_PRESS_MASK);
  g_signal_connect(win, "key-press-event", G_CALLBACK(on_key_press), NULL);

  GdkScreen *screen = gdk_screen_get_default();
  GdkVisual *visual = gdk_screen_get_rgba_visual(screen);

  if (visual != NULL) {
    gtk_widget_set_visual(win, visual);
  }

  g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

  /* left_frame | (mid_frame | right_frame) — dono resizable splits,
   * bottom_split ki tarah drag se resize honge, aur min-size se neeche
   * shrink/hide nahi honge */
  GtkWidget *main_split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
  GtkWidget *right_split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);

  gtk_widget_set_hexpand(main_split, TRUE);
  gtk_widget_set_vexpand(main_split, TRUE);
  gtk_widget_set_hexpand(right_split, TRUE);
  gtk_widget_set_vexpand(right_split, TRUE);

  gtk_paned_set_wide_handle(GTK_PANED(main_split), TRUE);
  gtk_paned_set_wide_handle(GTK_PANED(right_split), TRUE);

  /* ================= LEFT PANEL ================= */

  GtkWidget *left_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);

  /* ================= CPU GRAPH ================= */
  GtkWidget *cpu_card = gtk_frame_new(NULL);
  gtk_widget_set_name(cpu_card, "cpu_card");

  cpu_drawing_area = gtk_drawing_area_new();

  gtk_widget_set_hexpand(cpu_drawing_area, TRUE);
  gtk_widget_set_vexpand(cpu_drawing_area, TRUE);

  /* DRAW SIGNAL */
  g_signal_connect(cpu_drawing_area, "draw", G_CALLBACK(on_cpu_draw), NULL);

  gtk_container_add(GTK_CONTAINER(cpu_card), cpu_drawing_area);

  gtk_box_pack_start(GTK_BOX(left_box), cpu_card, TRUE, TRUE, 5);

  g_timeout_add(500, update_cpu, NULL);

  /* ================= NETWORK GRAPH ================= */
  net_drawing_area = gtk_drawing_area_new();

  gtk_widget_set_hexpand(net_drawing_area, TRUE);
  gtk_widget_set_vexpand(net_drawing_area, TRUE);

  g_signal_connect(net_drawing_area, "draw", G_CALLBACK(on_net_draw), NULL);

  gtk_box_pack_start(GTK_BOX(left_box), net_drawing_area, TRUE, TRUE, 5);

  g_timeout_add(1000, update_network, NULL);

  /* ================= CLOCK CARD ================= */

  clock_label = gtk_label_new("00:00:00");

  gtk_widget_set_name(clock_label, "clock_label");

  /* BIG FONT */
  PangoFontDescription *font =
      pango_font_description_from_string("Monospace 22");
  pango_font_description_free(font);

  gtk_box_pack_start(GTK_BOX(left_box), clock_label, FALSE, FALSE, 5);

  g_timeout_add_seconds(1, update_clock, NULL);

  GtkWidget *btn2 = gtk_button_new_with_label("NETWORK");
  g_signal_connect(btn2, "clicked", G_CALLBACK(run_script2), NULL);
  gtk_box_pack_start(GTK_BOX(left_box), btn2, FALSE, FALSE, 2);

  /* ================= FINAL ATTACH ================= */
  GtkWidget *left_frame = gtk_frame_new("SYSTEM PANEL");
  gtk_container_add(GTK_CONTAINER(left_frame), left_box);

  gtk_widget_set_size_request(left_frame, 220, -1);
  gtk_paned_pack1(GTK_PANED(main_split), left_frame, FALSE, FALSE);

  /* ================= CENTER TERMINAL ================= */

  GtkWidget *mid_frame = gtk_frame_new("SHELL");
  GtkWidget *term = vte_terminal_new();

  global_vte = VTE_TERMINAL(term);

  gtk_widget_set_hexpand(mid_frame, TRUE);
  gtk_widget_set_vexpand(mid_frame, TRUE);
  gtk_widget_set_hexpand(term, TRUE);
  gtk_widget_set_vexpand(term, TRUE);

  gtk_container_add(GTK_CONTAINER(mid_frame), term);

  gtk_widget_set_size_request(mid_frame, 400, -1);
  gtk_paned_pack1(GTK_PANED(right_split), mid_frame, TRUE, FALSE);

  apply_style(global_vte);

  gtk_widget_set_can_focus(term, TRUE);
  gtk_widget_grab_focus(term);

  g_signal_connect(global_vte, "child-exited", G_CALLBACK(on_child_exit), NULL);

  /* ================= RIGHT PANEL ================= */
  GtkWidget *right_frame = gtk_frame_new("SYSTEM MONITOR");
  gtk_widget_set_hexpand(right_frame, TRUE);
  gtk_widget_set_vexpand(right_frame, TRUE);

  GtkWidget *right_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);

  /* ================= RAM CARD ================= */
  GtkWidget *ram_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_name(ram_box, "ram_card");

  ram_drawing_area = gtk_drawing_area_new();
  gtk_widget_set_hexpand(ram_drawing_area, TRUE);
  gtk_widget_set_vexpand(ram_drawing_area, TRUE);

  g_signal_connect(ram_drawing_area, "draw", G_CALLBACK(on_ram_draw), NULL);

  gtk_box_pack_start(GTK_BOX(ram_box), ram_drawing_area, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(right_box), ram_box, TRUE, TRUE, 2);

  g_timeout_add(500, update_ram, NULL);

  /* ================= GLOBE ================= */
  GtkWidget *globe_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_name(globe_box, "globe_card");

  GtkWidget *globe = globe_widget_new();

  gtk_widget_set_hexpand(globe, TRUE);
  gtk_widget_set_vexpand(globe, TRUE);

  gtk_box_pack_start(GTK_BOX(globe_box), globe, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(right_box), globe_box, TRUE, TRUE, 2);

  /* ================= UPTIME ================= */

  uptime_label_box = gtk_label_new("UT: ...");
  gtk_widget_set_name(uptime_label_box, "uptime_box");

  gtk_box_pack_start(GTK_BOX(right_box), uptime_label_box, FALSE, FALSE, 2);

  g_timeout_add(1000, update_monitors, NULL);

  /* ===== 2 BUTTONS ===== */
  GtkWidget *btn1 = gtk_button_new_with_label("PROSSES");

  g_signal_connect(btn1, "clicked", G_CALLBACK(run_script1), NULL);

  gtk_box_pack_start(GTK_BOX(right_box), btn1, FALSE, FALSE, 2);

  /* ================= FINAL ATTACH ================= */
  gtk_container_add(GTK_CONTAINER(right_frame), right_box);

  gtk_widget_set_size_request(right_frame, 220, -1);
  gtk_paned_pack2(GTK_PANED(right_split), right_frame, FALSE, FALSE);

  gtk_paned_set_position(GTK_PANED(right_split), 950);

  gtk_paned_pack2(GTK_PANED(main_split), right_split, TRUE, FALSE);
  gtk_paned_set_position(GTK_PANED(main_split), 200);

  /* ================= KEYBOARD ================= */

  GtkWidget *back = gtk_button_new_with_label("backspace");
  GtkWidget *kbd = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_size_request(kbd, -1, 220);

  const char *r0[] = {"`", "1", "2", "3", "4", "5", "6",
                      "7", "8", "9", "0", "-", "="};

  GtkWidget *row0 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

  for (int i = 0; i < 13; i++) {
    GtkWidget *b = gtk_button_new_with_label(r0[i]);
    g_signal_connect(b, "clicked", G_CALLBACK(on_button), (gpointer)r0[i]);
    gtk_box_pack_start(GTK_BOX(row0), b, TRUE, TRUE, 2);
  }

  gtk_box_pack_start(GTK_BOX(kbd), row0, FALSE, FALSE, 2);
  gtk_box_pack_start(GTK_BOX(row0), back, TRUE, TRUE, 2);

  const char *r1[] = {"q", "w", "e", "r", "t", "y",  "u",
                      "i", "o", "p", "[", "]", "\\", "|"};

  GtkWidget *row1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

  /* TAB before Q */
  GtkWidget *tab = gtk_button_new_with_label("TAB");
  gtk_box_pack_start(GTK_BOX(row1), tab, FALSE, FALSE, 2);

  for (int i = 0; i < 14; i++) {
    GtkWidget *b = gtk_button_new_with_label(r1[i]);
    g_signal_connect(b, "clicked", G_CALLBACK(on_button), (gpointer)r1[i]);
    gtk_box_pack_start(GTK_BOX(row1), b, TRUE, TRUE, 2);
  }

  gtk_box_pack_start(GTK_BOX(kbd), row1, TRUE, FALSE, 2);

  GtkWidget *row2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
  GtkWidget *caps = gtk_button_new_with_label("CAPS");
  g_signal_connect(caps, "clicked", G_CALLBACK(on_caps), NULL);
  gtk_box_pack_start(GTK_BOX(row2), caps, TRUE, FALSE, 2);

  const char *r2[] = {"a", "s", "d", "f", "g", "h", "j", "k", "l"};

  for (int i = 0; i < 9; i++) {
    GtkWidget *b = gtk_button_new_with_label(r2[i]);
    g_signal_connect(b, "clicked", G_CALLBACK(on_button), (gpointer)r2[i]);
    gtk_box_pack_start(GTK_BOX(row2), b, TRUE, TRUE, 2);
  }

  GtkWidget *enter = gtk_button_new_with_label("ENTER");
  g_signal_connect(enter, "clicked", G_CALLBACK(on_button), "\n");
  gtk_box_pack_start(GTK_BOX(row2), enter, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(kbd), row2, TRUE, FALSE, 2);

  GtkWidget *row3 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
  GtkWidget *shift1 = gtk_button_new_with_label("SHIFT");
  g_signal_connect(shift1, "clicked", G_CALLBACK(on_shift), NULL);
  gtk_box_pack_start(GTK_BOX(row3), shift1, TRUE, TRUE, 2);

  const char *r3[] = {"z", "x", "c", "v", "b", "n", "m", ",", ".", "/"};

  for (int i = 0; i < 10; i++) {
    GtkWidget *b = gtk_button_new_with_label(r3[i]);
    g_signal_connect(b, "clicked", G_CALLBACK(on_button), (gpointer)r3[i]);
    gtk_box_pack_start(GTK_BOX(row3), b, TRUE, TRUE, 2);
  }

  GtkWidget *shift2 = gtk_button_new_with_label("SHIFT");
  g_signal_connect(shift2, "clicked", G_CALLBACK(on_shift), NULL);
  gtk_box_pack_start(GTK_BOX(row3), shift2, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(kbd), row3, TRUE, FALSE, 2);

  GtkWidget *row4 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
  GtkWidget *ctrl = gtk_button_new_with_label("CTRL");
  GtkWidget *alt = gtk_button_new_with_label("ALT");
  GtkWidget *space = gtk_button_new_with_label("SPACE");

  g_signal_connect(ctrl, "clicked", G_CALLBACK(on_ctrl), NULL);
  g_signal_connect(alt, "clicked", G_CALLBACK(on_alt), NULL);
  g_signal_connect(tab, "clicked", G_CALLBACK(on_button), "\t");
  g_signal_connect(space, "clicked", G_CALLBACK(on_button), " ");
  g_signal_connect(back, "clicked", G_CALLBACK(on_backspace), NULL);

  gtk_box_pack_start(GTK_BOX(row4), ctrl, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row4), tab, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row4), space, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row4), alt, TRUE, TRUE, 2);

  /* ARROWS */

  GtkWidget *row5 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
  GtkWidget *up = gtk_button_new_with_label("↑");
  GtkWidget *left = gtk_button_new_with_label("←");
  GtkWidget *down = gtk_button_new_with_label("↓");
  GtkWidget *right = gtk_button_new_with_label("→");

  g_signal_connect(up, "clicked", G_CALLBACK(on_button), "\x1b[A");
  g_signal_connect(down, "clicked", G_CALLBACK(on_button), "\x1b[B");
  g_signal_connect(right, "clicked", G_CALLBACK(on_button), "\x1b[C");
  g_signal_connect(left, "clicked", G_CALLBACK(on_button), "\x1b[D");

  gtk_box_pack_start(GTK_BOX(row5), left, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row5), up, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row5), down, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(row5), right, TRUE, TRUE, 2);
  gtk_box_pack_start(GTK_BOX(kbd), row5, TRUE, FALSE, 2);
  gtk_box_pack_start(GTK_BOX(kbd), row4, TRUE, FALSE, 2);

  GtkWidget *bottom_split = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);

  /* ============================================================
   * FILE MANAGER + KEYBOARD
   * ============================================================ */

  /* ---------- FILE MANAGER ---------- */

  GtkWidget *file_frame = gtk_frame_new("FILE MANAGER");
  gtk_widget_set_can_focus(file_frame, FALSE);

  GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
  gtk_widget_set_can_focus(scroll, FALSE);

  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_widget_set_hexpand(scroll, TRUE);

  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);

  flow = gtk_flow_box_new();
  gtk_widget_set_can_focus(flow, FALSE);

  /* ---------- TOP BAR ---------- */

  GtkWidget *fm_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  GtkWidget *top_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

  GtkWidget *back_btn = gtk_button_new_with_label("◀");
  GtkWidget *forward_btn = gtk_button_new_with_label("▶");
  GtkWidget *path_entry = gtk_entry_new();

  path_entry_global = path_entry;

  gtk_entry_set_text(GTK_ENTRY(path_entry), current_path);
  gtk_widget_set_hexpand(path_entry, TRUE);

  g_signal_connect(back_btn, "clicked", G_CALLBACK(go_back), NULL);

  g_signal_connect(forward_btn, "clicked", G_CALLBACK(load_dir_forward), NULL);

  g_signal_connect(path_entry, "activate", G_CALLBACK(on_path_activate), NULL);

  gtk_box_pack_start(GTK_BOX(top_bar), back_btn, FALSE, FALSE, 2);

  gtk_box_pack_start(GTK_BOX(top_bar), forward_btn, FALSE, FALSE, 2);

  gtk_box_pack_start(GTK_BOX(top_bar), path_entry, TRUE, TRUE, 2);

  gtk_container_add(GTK_CONTAINER(scroll), flow);

  gtk_box_pack_start(GTK_BOX(fm_box), top_bar, FALSE, FALSE, 2);

  gtk_box_pack_start(GTK_BOX(fm_box), scroll, TRUE, TRUE, 2);

  gtk_container_add(GTK_CONTAINER(file_frame), fm_box);

  gtk_widget_set_vexpand(flow, TRUE);
  gtk_widget_set_hexpand(flow, TRUE);

  /* rows ko top se pack karo, poori scroll height mein stretch na ho */
  gtk_widget_set_valign(flow, GTK_ALIGN_START);

  gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_SINGLE);

  gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 10000);

  gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 2);
  gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 2);

  g_signal_connect(flow, "button-press-event", G_CALLBACK(on_flow_click), NULL);

  load_dir(".");

  gtk_widget_set_hexpand(file_frame, TRUE);
  gtk_widget_set_vexpand(file_frame, TRUE);

  /* ---------- KEYBOARD ---------- */

  GtkWidget *kbd_frame = gtk_frame_new("KEYBOARD");

  gtk_container_add(GTK_CONTAINER(kbd_frame), kbd);

  gtk_widget_set_hexpand(kbd_frame, TRUE);
  gtk_widget_set_vexpand(kbd_frame, TRUE);

  gtk_widget_set_halign(kbd_frame, GTK_ALIGN_FILL);
  // gtk_widget_set_valign(kbd_frame, GTK_ALIGN_END);

  /* keyboard ko ek minimum usable width do taake divider zyada drag karne
   * par bhi ye hide na ho */
  gtk_widget_set_size_request(kbd_frame, 480, -1);

  gtk_paned_pack1(GTK_PANED(bottom_split), file_frame, TRUE, FALSE);
  gtk_paned_pack2(GTK_PANED(bottom_split), kbd_frame, FALSE, FALSE);

  gtk_paned_set_position(GTK_PANED(bottom_split), 850);
  gtk_paned_set_wide_handle(GTK_PANED(bottom_split), TRUE);

  gtk_widget_set_hexpand(bottom_split, TRUE);
  gtk_widget_set_vexpand(bottom_split, FALSE);

  /* ============================================================
   * OUTER VERTICAL SPLIT
   * ============================================================ */

  GtkWidget *outer_vsplit = gtk_paned_new(GTK_ORIENTATION_VERTICAL);

  gtk_paned_pack1(GTK_PANED(outer_vsplit), main_split, TRUE, FALSE);

  gtk_paned_pack2(GTK_PANED(outer_vsplit), bottom_split, FALSE, FALSE);

  gtk_paned_set_position(GTK_PANED(outer_vsplit), 650);
  gtk_paned_set_wide_handle(GTK_PANED(outer_vsplit), TRUE);

  gtk_widget_set_hexpand(outer_vsplit, TRUE);
  gtk_widget_set_vexpand(outer_vsplit, TRUE);

  gtk_container_add(GTK_CONTAINER(win), outer_vsplit);

  gtk_widget_show_all(win);

  spawn_shell(global_vte);

  gtk_widget_queue_resize(term);
  gtk_widget_queue_draw(term);

  g_idle_add(focus_terminal, NULL);

  gtk_main();
  return 0;
}
