#include <ctype.h>
#include <dirent.h>
#include <gtk/gtk.h>
#include <math.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum {
  COL_PID = 0,
  COL_NAME,
  COL_USER,
  COL_STATE,
  COL_CPU_TEXT,
  COL_MEM_TEXT,
  COL_CPU_VAL,
  COL_MEM_VAL,
  N_COLUMNS
};

/* ---------- Gauge indices ---------- */
enum {
  GAUGE_CPU = 0,
  GAUGE_MEM = 1,
  GAUGE_GPU = 2,
  GAUGE_DISK = 3,
  GAUGE_COUNT = 4
};

/* ---------- Globals ---------- */
static GtkListStore *store = NULL;
static GtkTreeModel *filter_model = NULL;
static GtkTreeModel *sort_model = NULL;
static GtkWidget *tree_view = NULL;
static GtkWidget *search_entry = NULL;
static GtkWidget *proc_count_label = NULL;
static GtkWidget *clock_label = NULL;
static GtkWidget *uptime_label = NULL;
static GtkWidget *status_label = NULL;

static gboolean on_window_key_press(GtkWidget *widget,
                                    GdkEventKey *event,
                                    gpointer user_data)
{
  (void)widget;
  (void)user_data;

  if (event->keyval == GDK_KEY_Escape)
  {
    g_application_quit(g_application_get_default());
    return TRUE;
  }

  return FALSE;
}

/* Circular neon gauges (CPU / RAM / GPU / DISK) */
static GtkWidget *gauge_area[GAUGE_COUNT] = {NULL, NULL, NULL, NULL};
static GtkWidget *gauge_detail_label[GAUGE_COUNT] = {NULL, NULL, NULL, NULL};
static gdouble gauge_percent[GAUGE_COUNT] = {0.0, 0.0, 0.0, 0.0};
static gboolean gpu_available = FALSE;
static const char *gauge_labels[GAUGE_COUNT] = {"CPU", "RAM", "GPU", "DISK"};
/* neon accent colors: cyan / purple / magenta-pink / green */
static const GdkRGBA gauge_colors[GAUGE_COUNT] = {
    {0.0, 0.95, 1.0, 1.0},  /* CPU - neon cyan  */
    {0.62, 0.36, 1.0, 1.0}, /* RAM - neon purple */
    {1.0, 0.18, 0.68, 1.0}, /* GPU - neon pink/magenta */
    {0.25, 1.0, 0.55, 1.0}, /* DISK - neon green */
};

static GHashTable *prev_proc_ticks = NULL; /* pid -> ticks (gpointer stuffed) */
static gulong prev_cpu_total = 0;
static gulong prev_cpu_idle = 0;
static gint64 prev_sample_us = 0;
static GHashTable *uid_name_cache = NULL;

/* ---------------------------------------------------------- */
/* Utility: read whole small file into a static buffer         */
/* ---------------------------------------------------------- */
static gboolean read_file(const char *path, char *buf, size_t buflen) {
  FILE *f = fopen(path, "r");
  if (!f)
    return FALSE;
  size_t n = fread(buf, 1, buflen - 1, f);
  buf[n] = '\0';
  fclose(f);
  return TRUE;
}

/* ---------------------------------------------------------- */
/* Get username for a uid, cached                               */
/* ---------------------------------------------------------- */
static const char *username_for_uid(uid_t uid) {
  gpointer key = GINT_TO_POINTER((gint)uid);
  const char *cached = g_hash_table_lookup(uid_name_cache, key);
  if (cached)
    return cached;

  struct passwd *pw = getpwuid(uid);
  const char *name = pw ? pw->pw_name : "?";
  char *dup = g_strdup(name);
  g_hash_table_insert(uid_name_cache, key, dup);
  return dup;
}

/* ---------------------------------------------------------- */
/* Read overall CPU usage percentage from /proc/stat            */
/* ---------------------------------------------------------- */
static double read_cpu_percent(void) {
  char buf[512];
  if (!read_file("/proc/stat", buf, sizeof(buf)))
    return 0.0;

  unsigned long user, nice, system, idle, iowait, irq, softirq, steal;
  if (sscanf(buf, "cpu  %lu %lu %lu %lu %lu %lu %lu %lu", &user, &nice, &system,
             &idle, &iowait, &irq, &softirq, &steal) < 4) {
    return 0.0;
  }

  unsigned long total =
      user + nice + system + idle + iowait + irq + softirq + steal;
  unsigned long idle_all = idle + iowait;

  double percent = 0.0;
  if (prev_cpu_total > 0) {
    unsigned long total_delta = total - prev_cpu_total;
    unsigned long idle_delta = idle_all - prev_cpu_idle;
    if (total_delta > 0) {
      percent =
          100.0 * (double)(total_delta - idle_delta) / (double)total_delta;
    }
  }
  prev_cpu_total = total;
  prev_cpu_idle = idle_all;
  return CLAMP(percent, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Read memory usage percentage from /proc/meminfo              */
/* ---------------------------------------------------------- */
static double read_mem_percent(gulong *total_kb_out, gulong *avail_kb_out) {
  char buf[2048];
  if (!read_file("/proc/meminfo", buf, sizeof(buf)))
    return 0.0;

  gulong mem_total = 0, mem_available = 0;
  char *line = strtok(buf, "\n");
  while (line) {
    if (!mem_total &&
        sscanf(line, "MemTotal: %lu kB", &mem_total) == 1) { /* got it */
    }
    if (!mem_available && sscanf(line, "MemAvailable: %lu kB",
                                 &mem_available) == 1) { /* got it */
    }
    line = strtok(NULL, "\n");
  }
  if (total_kb_out)
    *total_kb_out = mem_total;
  if (avail_kb_out)
    *avail_kb_out = mem_available;

  if (mem_total == 0)
    return 0.0;
  double used = (double)(mem_total - mem_available);
  return CLAMP(100.0 * used / (double)mem_total, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Read GPU usage percentage via nvidia-smi (best effort).      */
/* Falls back gracefully (gpu_available = FALSE) if no GPU/     */
/* driver tooling is present, e.g. on a plain CPU box.           */
/* ---------------------------------------------------------- */
static double read_gpu_percent(gboolean *available, char *name_out,
                               size_t name_out_len) {
  *available = FALSE;
  if (name_out && name_out_len > 0)
    name_out[0] = '\0';

  FILE *fp = popen("nvidia-smi --query-gpu=utilization.gpu,name "
                   "--format=csv,noheader,nounits 2>/dev/null",
                   "r");
  if (!fp)
    return 0.0;

  char line[256];
  double percent = 0.0;
  if (fgets(line, sizeof(line), fp)) {
    /* format: "37, NVIDIA GeForce RTX 3080" */
    char *comma = strchr(line, ',');
    if (comma) {
      *comma = '\0';
      percent = atof(line);
      char *gname = comma + 1;
      while (*gname == ' ')
        gname++;
      size_t glen = strlen(gname);
      while (glen > 0 && (gname[glen - 1] == '\n' || gname[glen - 1] == '\r'))
        gname[--glen] = '\0';
      if (name_out && glen > 0)
        g_strlcpy(name_out, gname, name_out_len);
      *available = TRUE;
    }
  }
  pclose(fp);
  return CLAMP(percent, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Read disk usage percentage for the root filesystem (best     */
/* effort) via statvfs(). Also reports used / total in GB so    */
/* the detail label under the gauge can show real numbers.       */
/* ---------------------------------------------------------- */
static double read_disk_percent(gdouble *total_gb_out, gdouble *used_gb_out) {
  struct statvfs vfs;
  if (statvfs("/", &vfs) != 0) {
    if (total_gb_out)
      *total_gb_out = 0.0;
    if (used_gb_out)
      *used_gb_out = 0.0;
    return 0.0;
  }

  double total_bytes = (double)vfs.f_blocks * (double)vfs.f_frsize;
  double free_bytes = (double)vfs.f_bfree * (double)vfs.f_frsize;
  double used_bytes = total_bytes - free_bytes;
  double gb = 1024.0 * 1024.0 * 1024.0;

  if (total_gb_out)
    *total_gb_out = total_bytes / gb;
  if (used_gb_out)
    *used_gb_out = used_bytes / gb;

  if (total_bytes <= 0.0)
    return 0.0;
  return CLAMP(100.0 * used_bytes / total_bytes, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Parse a single /proc/[pid]/stat file for state + utime/stime  */
/* ---------------------------------------------------------- */
static gboolean parse_proc_stat(int pid, char *out_state, long *utime,
                                long *stime) {
  char path[64];
  char buf[1024];
  g_snprintf(path, sizeof(path), "/proc/%d/stat", pid);
  if (!read_file(path, buf, sizeof(buf)))
    return FALSE;

  char *paren = strrchr(buf, ')');
  if (!paren)
    return FALSE;
  paren += 2; /* skip ") " */

  char state = '?';
  long ut = 0, st = 0;
  int matched =
      sscanf(paren, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld",
             &state, &ut, &st);
  if (matched < 3)
    return FALSE;

  *out_state = state;
  *utime = ut;
  *stime = st;
  return TRUE;
}

/* ---------------------------------------------------------- */
/* Read process name from /proc/[pid]/comm                      */
/* ---------------------------------------------------------- */
static void read_proc_name(int pid, char *out, size_t outlen) {
  char path[64];
  char buf[256];
  g_snprintf(path, sizeof(path), "/proc/%d/comm", pid);
  if (read_file(path, buf, sizeof(buf))) {
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
      buf[--len] = '\0';
    g_strlcpy(out, buf, outlen);
  } else {
    g_strlcpy(out, "?", outlen);
  }
}

/* ---------------------------------------------------------- */
/* Read RSS memory (kB) for a pid from /proc/[pid]/status        */
/* ---------------------------------------------------------- */
static gulong read_proc_rss_kb(int pid) {
  char path[64];
  char buf[4096];
  g_snprintf(path, sizeof(path), "/proc/%d/status", pid);
  if (!read_file(path, buf, sizeof(buf)))
    return 0;

  gulong rss = 0;
  char *line = strtok(buf, "\n");
  while (line) {
    if (sscanf(line, "VmRSS: %lu kB", &rss) == 1)
      break;
    line = strtok(NULL, "\n");
  }
  return rss;
}

/* ---------------------------------------------------------- */
/* Human friendly state letter -> word                          */
/* ---------------------------------------------------------- */
static const char *state_word(char c) {
  switch (c) {
  case 'R':
    return "RUNNING";
  case 'S':
    return "SLEEPING";
  case 'D':
    return "DISK-WAIT";
  case 'Z':
    return "ZOMBIE";
  case 'T':
    return "STOPPED";
  case 't':
    return "TRACED";
  case 'X':
    return "DEAD";
  case 'I':
    return "IDLE";
  default:
    return "UNKNOWN";
  }
}

/* ---------------------------------------------------------- */
/* Draw a single neon circular gauge (CPU / RAM / GPU / DISK)    */
/* ---------------------------------------------------------- */
static gboolean on_gauge_draw(GtkWidget *widget, cairo_t *cr,
                              gpointer user_data) {
  int idx = GPOINTER_TO_INT(user_data);

  GtkAllocation alloc;
  gtk_widget_get_allocation(widget, &alloc);
  double w = alloc.width;
  double h = alloc.height;
  double cx = w / 2.0;
  double cy = h / 2.0;
  double radius = MIN(w, h) / 2.0 - 12.0;
  if (radius < 4.0)
    radius = 4.0;

  double start_angle = -M_PI / 2.0; /* 12 o'clock */
  gboolean unavailable = (idx == GAUGE_GPU && !gpu_available);
  double percent = unavailable ? 0.0 : gauge_percent[idx];
  double frac = CLAMP(percent / 100.0, 0.0, 1.0);
  double end_angle = start_angle + frac * 2.0 * M_PI;

  GdkRGBA col = gauge_colors[idx];
  if (unavailable) {
    col.red = col.green = col.blue = 0.45;
  }

  /* dim background track */
  cairo_set_line_width(cr, 10);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.06);
  cairo_arc(cr, cx, cy, radius, 0, 2 * M_PI);
  cairo_stroke(cr);

  /* soft outer glow: several wide, low-alpha passes */
  if (!unavailable && frac > 0.0) {
    for (int g = 5; g >= 1; g--) {
      cairo_set_line_width(cr, 8.0 + g * 3.0);
      cairo_set_source_rgba(cr, col.red, col.green, col.blue, 0.035);
      cairo_arc(cr, cx, cy, radius, start_angle, end_angle);
      cairo_stroke(cr);
    }
  }

  /* crisp neon arc */
  cairo_set_line_width(cr, 7.0);
  cairo_set_source_rgba(cr, col.red, col.green, col.blue,
                        unavailable ? 0.5 : 1.0);
  cairo_arc(cr, cx, cy, radius, start_angle, end_angle);
  cairo_stroke(cr);

  /* small glowing dot at the end of the arc (skip if empty) */
  if (!unavailable && frac > 0.0) {
    double ex = cx + radius * cos(end_angle);
    double ey = cy + radius * sin(end_angle);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.9);
    cairo_arc(cr, ex, ey, 4.0, 0, 2 * M_PI);
    cairo_fill(cr);
  }

  /* center percentage / N-A text */
  char txt[16];
  if (unavailable)
    g_snprintf(txt, sizeof(txt), "N/A");
  else
    g_snprintf(txt, sizeof(txt), "%.0f%%", percent);

  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 20);
  cairo_text_extents_t ext;
  cairo_text_extents(cr, txt, &ext);
  cairo_set_source_rgba(cr, col.red, col.green, col.blue,
                        unavailable ? 0.7 : 1.0);
  cairo_move_to(cr, cx - ext.width / 2.0 - ext.x_bearing,
                cy - ext.height / 2.0 - ext.y_bearing - 4);
  cairo_show_text(cr, txt);

  /* label under the percentage, inside the ring */
  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, 10);
  cairo_text_extents(cr, gauge_labels[idx], &ext);
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.55);
  cairo_move_to(cr, cx - ext.width / 2.0 - ext.x_bearing, cy + 14);
  cairo_show_text(cr, gauge_labels[idx]);

  return FALSE;
}

/* ---------------------------------------------------------- */
/* Refresh the whole process table                               */
/* ---------------------------------------------------------- */
static gboolean refresh_processes(gpointer user_data) {
  (void)user_data;

  /* --- system-wide stats --- */
  double cpu_pct = read_cpu_percent();
  gulong mem_total_kb = 0, mem_avail_kb = 0;
  double mem_pct = read_mem_percent(&mem_total_kb, &mem_avail_kb);

  char gpu_name[128];
  gboolean gpu_ok = FALSE;
  double gpu_pct = read_gpu_percent(&gpu_ok, gpu_name, sizeof(gpu_name));
  gpu_available = gpu_ok;

  gdouble disk_total_gb = 0.0, disk_used_gb = 0.0;
  double disk_pct = read_disk_percent(&disk_total_gb, &disk_used_gb);

  gauge_percent[GAUGE_CPU] = cpu_pct;
  gauge_percent[GAUGE_MEM] = mem_pct;
  gauge_percent[GAUGE_GPU] = gpu_pct;
  gauge_percent[GAUGE_DISK] = disk_pct;

  if (gauge_detail_label[GAUGE_CPU]) {
    char t[32];
    g_snprintf(t, sizeof(t), "%ld CORES", sysconf(_SC_NPROCESSORS_ONLN));
    gtk_label_set_text(GTK_LABEL(gauge_detail_label[GAUGE_CPU]), t);
  }
  if (gauge_detail_label[GAUGE_MEM]) {
    char t[48];
    g_snprintf(t, sizeof(t), "%.1f / %.1f GB",
               (double)(mem_total_kb - mem_avail_kb) / (1024.0 * 1024.0),
               (double)mem_total_kb / (1024.0 * 1024.0));
    gtk_label_set_text(GTK_LABEL(gauge_detail_label[GAUGE_MEM]), t);
  }
  if (gauge_detail_label[GAUGE_GPU]) {
    if (gpu_available && gpu_name[0])
      gtk_label_set_text(GTK_LABEL(gauge_detail_label[GAUGE_GPU]), gpu_name);
    else
      gtk_label_set_text(GTK_LABEL(gauge_detail_label[GAUGE_GPU]),
                         "NO GPU DETECTED");
  }
  if (gauge_detail_label[GAUGE_DISK]) {
    char t[48];
    g_snprintf(t, sizeof(t), "%.1f / %.1f GB", disk_used_gb, disk_total_gb);
    gtk_label_set_text(GTK_LABEL(gauge_detail_label[GAUGE_DISK]), t);
  }

  for (int i = 0; i < GAUGE_COUNT; i++) {
    if (gauge_area[i])
      gtk_widget_queue_draw(gauge_area[i]);
  }

  /* --- elapsed time for per-process cpu% calc --- */
  gint64 now_us = g_get_monotonic_time();
  double elapsed_sec =
      (prev_sample_us > 0) ? (now_us - prev_sample_us) / 1e6 : 1.0;
  if (elapsed_sec <= 0.0)
    elapsed_sec = 1.0;
  prev_sample_us = now_us;

  long clk_tck = sysconf(_SC_CLK_TCK);
  if (clk_tck <= 0)
    clk_tck = 100;

  GHashTable *new_prev_ticks = g_hash_table_new(g_direct_hash, g_direct_equal);

  /* Remember which process (by PID) is currently selected so we can
   *     restore the selection/focus after the table is rebuilt below —
   *     otherwise every refresh silently deselects whatever the user
   *     was about to terminate. */
  GtkTreeSelection *tree_sel =
      gtk_tree_view_get_selection(GTK_TREE_VIEW(tree_view));
  gint selected_pid = -1;
  {
    GtkTreeModel *sel_model = NULL;
    GtkTreeIter sel_iter;
    if (gtk_tree_selection_get_selected(tree_sel, &sel_model, &sel_iter)) {
      gtk_tree_model_get(sel_model, &sel_iter, COL_PID, &selected_pid, -1);
    }
  }

  gtk_list_store_clear(store);

  DIR *proc_dir = opendir("/proc");
  if (!proc_dir)
    return TRUE;

  struct dirent *entry;
  int count = 0;

  while ((entry = readdir(proc_dir)) != NULL) {
    if (!isdigit((unsigned char)entry->d_name[0]))
      continue;
    int pid = atoi(entry->d_name);
    if (pid <= 0)
      continue;

    char state = '?';
    long utime = 0, stime = 0;
    if (!parse_proc_stat(pid, &state, &utime, &stime))
      continue;

    char name[256];
    read_proc_name(pid, name, sizeof(name));

    char stat_path[64];
    g_snprintf(stat_path, sizeof(stat_path), "/proc/%d", pid);
    struct stat st;
    uid_t owner_uid = 0;
    if (stat(stat_path, &st) == 0)
      owner_uid = st.st_uid;
    const char *user = username_for_uid(owner_uid);

    long total_ticks = utime + stime;
    gpointer key = GINT_TO_POINTER(pid);
    gpointer prev_val = g_hash_table_lookup(prev_proc_ticks, key);
    long prev_ticks = prev_val ? GPOINTER_TO_INT(prev_val) : total_ticks;

    double cpu_percent = 0.0;
    if (prev_val) {
      long delta_ticks = total_ticks - prev_ticks;
      if (delta_ticks < 0)
        delta_ticks = 0;
      cpu_percent =
          100.0 * ((double)delta_ticks / (double)clk_tck) / elapsed_sec;
    }
    g_hash_table_insert(new_prev_ticks, key, GINT_TO_POINTER((int)total_ticks));

    gulong rss_kb = read_proc_rss_kb(pid);
    double mem_proc_pct =
        (mem_total_kb > 0) ? (100.0 * rss_kb / (double)mem_total_kb) : 0.0;

    char cpu_col[16];
    g_snprintf(cpu_col, sizeof(cpu_col), "%.1f%%",
               CLAMP(cpu_percent, 0.0, 999.0));
    char mem_col[16];
    g_snprintf(mem_col, sizeof(mem_col), "%.2f%%", mem_proc_pct);

    GtkTreeIter iter;
    gtk_list_store_append(store, &iter);
    gtk_list_store_set(store, &iter, COL_PID, pid, COL_NAME, name, COL_USER,
                       user, COL_STATE, state_word(state), COL_CPU_TEXT,
                       cpu_col, COL_MEM_TEXT, mem_col, COL_CPU_VAL, cpu_percent,
                       COL_MEM_VAL, mem_proc_pct, -1);

    count++;
  }
  closedir(proc_dir);

  if (prev_proc_ticks)
    g_hash_table_destroy(prev_proc_ticks);
  prev_proc_ticks = new_prev_ticks;

  /* Re-select the same PID (if it still exists / is still visible under
   *     the current search filter) so the row stays highlighted and
   *     TERMINATE keeps targeting the process the user actually clicked. */
  if (selected_pid != -1) {
    GtkTreeIter store_iter;
    gboolean valid =
        gtk_tree_model_get_iter_first(GTK_TREE_MODEL(store), &store_iter);
    while (valid) {
      gint pid_val = -1;
      gtk_tree_model_get(GTK_TREE_MODEL(store), &store_iter, COL_PID, &pid_val,
                         -1);
      if (pid_val == selected_pid) {
        GtkTreeIter filter_iter, sort_iter;
        if (gtk_tree_model_filter_convert_child_iter_to_iter(
                GTK_TREE_MODEL_FILTER(filter_model), &filter_iter,
                &store_iter) &&
            gtk_tree_model_sort_convert_child_iter_to_iter(
                GTK_TREE_MODEL_SORT(sort_model), &sort_iter, &filter_iter)) {
          gtk_tree_selection_select_iter(tree_sel, &sort_iter);
        }
        break;
      }
      valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(store), &store_iter);
    }
  }

  char count_str[64];
  g_snprintf(count_str, sizeof(count_str), "%d PROCESSES TRACKED", count);
  gtk_label_set_text(GTK_LABEL(proc_count_label), count_str);

  return G_SOURCE_CONTINUE;
}

/* ---------------------------------------------------------- */
/* Search filter                                                 */
/* ---------------------------------------------------------- */
static gboolean filter_visible_func(GtkTreeModel *model, GtkTreeIter *iter,
                                    gpointer data) {
  (void)data;
  const char *query = gtk_entry_get_text(GTK_ENTRY(search_entry));
  if (!query || query[0] == '\0')
    return TRUE;

  gchar *name = NULL;
  gint pid = 0;
  gtk_tree_model_get(model, iter, COL_NAME, &name, COL_PID, &pid, -1);

  gboolean visible = FALSE;
  if (name) {
    gchar *name_lower = g_ascii_strdown(name, -1);
    gchar *query_lower = g_ascii_strdown(query, -1);
    if (strstr(name_lower, query_lower) != NULL)
      visible = TRUE;

    char pid_str[16];
    g_snprintf(pid_str, sizeof(pid_str), "%d", pid);
    if (strstr(pid_str, query) != NULL)
      visible = TRUE;

    g_free(name_lower);
    g_free(query_lower);
    g_free(name);
  }
  return visible;
}

static void on_search_changed(GtkEditable *editable, gpointer data) {
  (void)editable;
  (void)data;
  gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(filter_model));
}

/* ---------------------------------------------------------- */
/* Kill selected process                                          */
/* ---------------------------------------------------------- */
static void on_terminate_clicked(GtkButton *button, gpointer data) {
  (void)button;
  (void)data;
  GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(tree_view));
  GtkTreeModel *model;
  GtkTreeIter iter;

  if (!gtk_tree_selection_get_selected(sel, &model, &iter)) {
    gtk_label_set_text(GTK_LABEL(status_label), ">> NO TARGET SELECTED");
    return;
  }

  gint pid = 0;
  gchar *name = NULL;
  gtk_tree_model_get(model, &iter, COL_PID, &pid, COL_NAME, &name, -1);

  if (kill((pid_t)pid, SIGTERM) == 0) {
    char msg[128];
    g_snprintf(msg, sizeof(msg), ">> SIGTERM SENT TO [%d] %s", pid,
               name ? name : "?");
    gtk_label_set_text(GTK_LABEL(status_label), msg);
  } else {
    char msg[160];
    g_snprintf(msg, sizeof(msg), ">> ACCESS DENIED — CANNOT TERMINATE [%d] %s",
               pid, name ? name : "?");
    gtk_label_set_text(GTK_LABEL(status_label), msg);
  }
  g_free(name);
}

/* ---------------------------------------------------------- */
/* Column helper                                                  */
/* ---------------------------------------------------------- */
static void add_text_column(GtkWidget *tv, const char *title, int model_col,
                            gboolean expand) {
  GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
  g_object_set(renderer, "xalign", 0.0, NULL);
  GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
      title, renderer, "text", model_col, NULL);
  gtk_tree_view_column_set_resizable(col, TRUE);
  gtk_tree_view_column_set_sort_column_id(col, model_col);
  if (expand)
    gtk_tree_view_column_set_expand(col, TRUE);
  gtk_tree_view_append_column(GTK_TREE_VIEW(tv), col);
}

/* ---------------------------------------------------------- */
/* Build one neon circular gauge chip (drawing area + labels)    */
/* ---------------------------------------------------------- */
static GtkWidget *make_gauge_chip(int idx) {
  GtkWidget *chip = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_style_context_add_class(gtk_widget_get_style_context(chip), "glass-chip");
  gtk_style_context_add_class(gtk_widget_get_style_context(chip), "gauge-chip");
  gtk_container_set_border_width(GTK_CONTAINER(chip), 10);
  gtk_widget_set_hexpand(chip, TRUE);

  GtkWidget *area = gtk_drawing_area_new();
  gtk_widget_set_size_request(area, 128, 128);
  gtk_widget_set_halign(area, GTK_ALIGN_CENTER);
  gtk_style_context_add_class(gtk_widget_get_style_context(area),
                              "cyber-gauge");
  g_signal_connect(area, "draw", G_CALLBACK(on_gauge_draw),
                   GINT_TO_POINTER(idx));

  GtkWidget *detail = gtk_label_new("");
  gtk_style_context_add_class(gtk_widget_get_style_context(detail),
                              "cyber-stat-label");
  gtk_widget_set_halign(detail, GTK_ALIGN_CENTER);

  gtk_box_pack_start(GTK_BOX(chip), area, TRUE, TRUE, 4);
  gtk_box_pack_start(GTK_BOX(chip), detail, FALSE, FALSE, 0);

  gauge_area[idx] = area;
  gauge_detail_label[idx] = detail;

  return chip;
}

/* ---------------------------------------------------------- */
/* Embedded CYBER NEON GLASS theme (no external CSS file needed) */
/* ---------------------------------------------------------- */

static const char *CYBER_CSS =
"* { font-family: \"JetBrains Mono\", \"Fira Code\", Monospace; }"

/* ---- Main window ---- */
".cyber-window {"
" background-color: #000000;"
" color: #d9f9ff;"
"}"


/* ---- Panels ---- */
".glass-panel {"
" background-color: rgba(2,4,8,0.97);"
" border: 1px solid rgba(0,255,242,0.30);"
" border-radius: 14px;"
" box-shadow: 0 0 22px rgba(0,255,242,0.10);"
"}"

".glass-header {"
" border: 1px solid rgba(185,103,255,0.30);"
" box-shadow: 0 0 25px rgba(185,103,255,0.10);"
"}"


/* ---- Status ---- */
".cyber-statusbar {"
" border: 1px solid rgba(255,46,176,0.25);"
" box-shadow: 0 0 15px rgba(255,46,176,0.08);"
"}"


/* ---- Chips ---- */
".glass-chip {"
" background-color: rgba(1,3,7,0.95);"
" border: 1px solid rgba(0,255,242,0.20);"
" padding:3px 15px;"
" border-radius: 10px;"
"}"


".glass-chip-title {"
" color: rgba(217,249,255,0.55);"
" font-size: 9px;"
" letter-spacing: 1px;"
" font-weight: 700;"
"}"


".glass-live-dot {"
" color:#ff2fb1;"
" font-size:12px;"
" text-shadow:0 0 8px #ff2fb1;"
"}"

/* ---- Search input ---- */
".cyber-entry {"
" background-color:rgba(0,0,0,0.95);"
" border:1px solid rgba(0,255,242,0.30);"
" border-radius:6px;"
" color:#d9f9ff;"
" caret-color:#00fff2;"
" font-size:11px;"
" padding:7px 10px;"
" min-height:0;"
"}"


".cyber-entry:focus {"
" border:1px solid #00fff2;"
" box-shadow:0 0 8px rgba(0,255,242,0.35);"
"}"



/* ---- Kill button ---- */
".cyber-danger-btn {"
" background-image:linear-gradient(180deg,"
" rgba(255,46,176,0.25),"
" rgba(255,46,176,0.10));"
" border:1px solid rgba(255,46,176,0.55);"
" border-radius:6px;"
" color:#ffe3f3;"
" font-size:10px;"
" font-weight:500;"
" padding:0px 12px;"
"}"


".cyber-danger-btn:hover {"
" box-shadow:0 0 12px rgba(255,46,176,0.45);"
"}"

/* ---- Process tree ---- */
".cyber-tree {"
" background-color:transparent;"
" color:#d9f9ff;"
" font-size:10px;"
"}"


".cyber-tree:selected {"
" background-color:rgba(0,255,242,0.18);"
" color:white;"
"}"


".cyber-tree header button {"
" background-color:rgba(0,0,0,0.95);"
" color:rgba(185,103,255,0.85);"
" border:none;"
" border-bottom:1px solid rgba(0,255,242,0.30);"
" font-size:9px;"
" font-weight:700;"
" letter-spacing:1px;"
" padding:3px 6px;"
"}"


".cyber-tree row {"
" min-height:20px;"
"}"


/* ---- Table wrapper ---- */
".cyber-table-wrap {"
" border:1px solid rgba(0,255,242,0.18);"
"}";

/* ---------------------------------------------------------- */
/* Build the CSS provider — theme is embedded, no external file  */
/* ---------------------------------------------------------- */
static void load_css(void) {
  GtkCssProvider *provider = gtk_css_provider_new();
  GError *error = NULL;
  gtk_css_provider_load_from_data(provider, CYBER_CSS, -1, &error);
  if (error) {
    g_printerr("CSS load warning: %s\n", error->message);
    g_error_free(error);
  }
  gtk_style_context_add_provider_for_screen(
      gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(provider);
}

/* ---------------------------------------------------------- */
/* Activate                                                       */
/* ---------------------------------------------------------- */
static void activate(GtkApplication *app, gpointer user_data) {
  (void)user_data;

  prev_proc_ticks = g_hash_table_new(g_direct_hash, g_direct_equal);
  uid_name_cache =
      g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

  GtkWidget *window = gtk_application_window_new(app);
  load_css();
  gtk_window_set_title(GTK_WINDOW(window), "NEXUS MONITOR // root@system");
  gtk_window_set_default_size(GTK_WINDOW(window), 1200, 780);
  gtk_style_context_add_class(gtk_widget_get_style_context(window),
                              "cyber-window");

  GtkWidget *root_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

  gtk_container_add(GTK_CONTAINER(window), root_box);
  gtk_container_set_border_width(GTK_CONTAINER(root_box), 2);

  /* ---- Header (glass panel) ---- */
  GtkWidget *header = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_style_context_add_class(gtk_widget_get_style_context(header),
                              "glass-panel");
  gtk_style_context_add_class(gtk_widget_get_style_context(header),
                              "glass-header");
  gtk_container_set_border_width(GTK_CONTAINER(header), 20);

  GtkWidget *title_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  GtkWidget *badge = gtk_label_new("\xE2\x97\x89"); /* glowing dot */
  gtk_style_context_add_class(gtk_widget_get_style_context(badge),
                              "glass-live-dot");

  gtk_box_pack_start(GTK_BOX(header), title_row, FALSE, FALSE, 0);

  /* stats row — CPU / RAM / GPU / DISK neon circular gauges, each in its
   *     own frosted glass chip */
  GtkWidget *stats_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
  gtk_widget_set_margin_top(stats_row, 16);

  GtkWidget *cpu_chip = make_gauge_chip(GAUGE_CPU);
  GtkWidget *mem_chip = make_gauge_chip(GAUGE_MEM);
  GtkWidget *gpu_chip = make_gauge_chip(GAUGE_GPU);
  GtkWidget *disk_chip = make_gauge_chip(GAUGE_DISK);

  gtk_box_pack_start(GTK_BOX(stats_row), cpu_chip, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(stats_row), mem_chip, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(stats_row), gpu_chip, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(stats_row), disk_chip, TRUE, TRUE, 0);

  gtk_box_pack_start(GTK_BOX(header), stats_row, FALSE, FALSE, 0);

  /* toolbar row: search + terminate + count, inside its own glass chip */
  GtkWidget *tool_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_style_context_add_class(gtk_widget_get_style_context(tool_row),
                              "glass-chip");
  gtk_container_set_border_width(GTK_CONTAINER(tool_row), 10);
  gtk_widget_set_margin_top(tool_row, 12);

  GtkWidget *prompt_label = gtk_label_new("$");
  gtk_style_context_add_class(gtk_widget_get_style_context(prompt_label),
                              "cyber-prompt");
  gtk_widget_set_valign(prompt_label, GTK_ALIGN_CENTER);

  search_entry = gtk_search_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(search_entry),
                                 "filter by name or pid...");
  gtk_style_context_add_class(gtk_widget_get_style_context(search_entry),
                              "cyber-entry");
  gtk_widget_set_hexpand(search_entry, TRUE);
  gtk_widget_set_valign(search_entry, GTK_ALIGN_CENTER);
  g_signal_connect(search_entry, "changed", G_CALLBACK(on_search_changed),
                   NULL);

  GtkWidget *entry_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_pack_start(GTK_BOX(entry_row), prompt_label, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(entry_row), search_entry, TRUE, TRUE, 0);

  GtkWidget *terminate_btn = gtk_button_new_with_label("TERMINATE");
  gtk_style_context_add_class(gtk_widget_get_style_context(terminate_btn),
                              "cyber-danger-btn");
  gtk_widget_set_size_request(terminate_btn, 110, 34);
  gtk_widget_set_valign(terminate_btn, GTK_ALIGN_CENTER);
  g_signal_connect(terminate_btn, "clicked", G_CALLBACK(on_terminate_clicked),
                   NULL);
  gtk_box_pack_start(GTK_BOX(entry_row), terminate_btn, FALSE, FALSE, 0);

  proc_count_label = gtk_label_new("0 PROCESSES TRACKED");
  gtk_widget_set_halign(proc_count_label, GTK_ALIGN_START);

  GtkWidget *search_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_box_pack_start(GTK_BOX(search_box), entry_row, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(search_box), proc_count_label, FALSE, FALSE, 0);

  gtk_box_pack_start(GTK_BOX(tool_row), search_box, TRUE, TRUE, 0);

  gtk_box_pack_start(GTK_BOX(header), tool_row, FALSE, FALSE, 0);

  gtk_box_pack_start(GTK_BOX(root_box), header, FALSE, FALSE, 0);

  /* ---- Process table ---- */
  store = gtk_list_store_new(N_COLUMNS, G_TYPE_INT, /* PID */
                             G_TYPE_STRING,         /* NAME */
                             G_TYPE_STRING,         /* USER */
                             G_TYPE_STRING,         /* STATE */
                             G_TYPE_STRING,         /* CPU TEXT */
                             G_TYPE_STRING,         /* MEM TEXT */
                             G_TYPE_DOUBLE,         /* CPU VAL */
                             G_TYPE_DOUBLE);        /* MEM VAL */

  filter_model = gtk_tree_model_filter_new(GTK_TREE_MODEL(store), NULL);
  gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(filter_model),
                                         filter_visible_func, NULL, NULL);

  sort_model = gtk_tree_model_sort_new_with_model(filter_model);
  gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(sort_model),
                                       COL_CPU_VAL, GTK_SORT_DESCENDING);

  tree_view = gtk_tree_view_new_with_model(sort_model);
  gtk_style_context_add_class(gtk_widget_get_style_context(tree_view),
                              "cyber-tree");
  gtk_tree_view_set_enable_search(GTK_TREE_VIEW(tree_view), FALSE);

  add_text_column(tree_view, "PID", COL_PID, FALSE);
  add_text_column(tree_view, "PROCESS", COL_NAME, TRUE);
  add_text_column(tree_view, "USER", COL_USER, FALSE);
  add_text_column(tree_view, "STATE", COL_STATE, FALSE);
  add_text_column(tree_view, "CPU", COL_CPU_TEXT, FALSE);
  add_text_column(tree_view, "MEM", COL_MEM_TEXT, FALSE);

  GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
  gtk_container_add(GTK_CONTAINER(scroll), tree_view);
  gtk_widget_set_vexpand(scroll, TRUE);

  GtkWidget *table_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

  gtk_style_context_add_class(gtk_widget_get_style_context(table_wrap),
                              "glass-panel");
  gtk_style_context_add_class(gtk_widget_get_style_context(table_wrap),
                              "cyber-table-wrap");
  gtk_container_set_border_width(GTK_CONTAINER(table_wrap), 14);
  gtk_box_pack_start(GTK_BOX(table_wrap), scroll, TRUE, TRUE, 0);

  gtk_box_pack_start(GTK_BOX(root_box), table_wrap, TRUE, TRUE, 0);


  // /* ---- Status bar (glass panel) ---- */
  GtkWidget *status_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

  gtk_box_pack_start(GTK_BOX(root_box), status_bar, FALSE, FALSE, 0);
  g_signal_connect(G_OBJECT(window), "key-press-event", G_CALLBACK(on_window_key_press), NULL);
  /* Kick off periodic refresh */
  refresh_processes(NULL);
  g_timeout_add(1500, refresh_processes, NULL);
  gtk_window_set_default_size(GTK_WINDOW(window), 500, 780);

  gtk_widget_show_all(window);
}

int main(int argc, char **argv) {
  GtkApplication *app =
      gtk_application_new("com.nexus.monitor", G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
  int status = g_application_run(G_APPLICATION(app), argc, argv);
  g_object_unref(app);
  return status;
}
