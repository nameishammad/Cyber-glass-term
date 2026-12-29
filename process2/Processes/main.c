#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <ctype.h>
#include <unistd.h>
#include <signal.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

/* ---------- Columns for the process list store ---------- */
enum {
    COL_PID = 0,
    COL_NAME,
    COL_USER,
    COL_STATE,
    COL_CPU_TEXT,
    COL_MEM_TEXT,
    COL_CPU_VAL,   /* raw double, used for sorting */
    COL_MEM_VAL,
    N_COLUMNS
};

/* ---------- Globals ---------- */
static GtkListStore       *store           = NULL;
static GtkTreeModel       *filter_model     = NULL;
static GtkTreeModel       *sort_model       = NULL;
static GtkWidget          *tree_view        = NULL;
static GtkWidget          *search_entry     = NULL;
static GtkWidget          *cpu_bar          = NULL;
static GtkWidget          *mem_bar          = NULL;
static GtkWidget          *proc_count_label = NULL;
static GtkWidget          *clock_label      = NULL;
static GtkWidget          *uptime_label     = NULL;
static GtkWidget          *status_label     = NULL;

static GHashTable *prev_proc_ticks = NULL;   /* pid -> ticks (gpointer stuffed) */
static gulong prev_cpu_total = 0;
static gulong prev_cpu_idle  = 0;
static gint64 prev_sample_us = 0;
static GHashTable *uid_name_cache = NULL;

/* ---------------------------------------------------------- */
/* Utility: read whole small file into a static buffer         */
/* ---------------------------------------------------------- */
static gboolean read_file(const char *path, char *buf, size_t buflen) {
    FILE *f = fopen(path, "r");
    if (!f) return FALSE;
    size_t n = fread(buf, 1, buflen - 1, f);
    buf[n] = '\0';
    fclose(f);
    return TRUE;
}

/* ---------------------------------------------------------- */
/* Get username for a uid, cached                               */
/* ---------------------------------------------------------- */
static const char *username_for_uid(uid_t uid) {
    gpointer key = GINT_TO_POINTER((gint) uid);
    const char *cached = g_hash_table_lookup(uid_name_cache, key);
    if (cached) return cached;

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
    if (!read_file("/proc/stat", buf, sizeof(buf))) return 0.0;

    unsigned long user, nice, system, idle, iowait, irq, softirq, steal;
    if (sscanf(buf, "cpu  %lu %lu %lu %lu %lu %lu %lu %lu",
               &user, &nice, &system, &idle, &iowait, &irq, &softirq, &steal) < 4) {
        return 0.0;
    }

    unsigned long total = user + nice + system + idle + iowait + irq + softirq + steal;
    unsigned long idle_all = idle + iowait;

    double percent = 0.0;
    if (prev_cpu_total > 0) {
        unsigned long total_delta = total - prev_cpu_total;
        unsigned long idle_delta  = idle_all - prev_cpu_idle;
        if (total_delta > 0) {
            percent = 100.0 * (double)(total_delta - idle_delta) / (double)total_delta;
        }
    }
    prev_cpu_total = total;
    prev_cpu_idle  = idle_all;
    return CLAMP(percent, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Read memory usage percentage from /proc/meminfo              */
/* ---------------------------------------------------------- */
static double read_mem_percent(gulong *total_kb_out, gulong *avail_kb_out) {
    char buf[2048];
    if (!read_file("/proc/meminfo", buf, sizeof(buf))) return 0.0;

    gulong mem_total = 0, mem_available = 0;
    char *line = strtok(buf, "\n");
    while (line) {
        if (!mem_total && sscanf(line, "MemTotal: %lu kB", &mem_total) == 1) { /* got it */ }
        if (!mem_available && sscanf(line, "MemAvailable: %lu kB", &mem_available) == 1) { /* got it */ }
        line = strtok(NULL, "\n");
    }
    if (total_kb_out) *total_kb_out = mem_total;
    if (avail_kb_out) *avail_kb_out = mem_available;

    if (mem_total == 0) return 0.0;
    double used = (double)(mem_total - mem_available);
    return CLAMP(100.0 * used / (double)mem_total, 0.0, 100.0);
}

/* ---------------------------------------------------------- */
/* Read system uptime string                                    */
/* ---------------------------------------------------------- */
static void read_uptime_str(char *out, size_t outlen) {
    char buf[128];
    if (!read_file("/proc/uptime", buf, sizeof(buf))) {
        g_snprintf(out, outlen, "UPTIME: --:--:--");
        return;
    }
    double up = 0;
    sscanf(buf, "%lf", &up);
    int secs = (int) up;
    int h = secs / 3600;
    int m = (secs % 3600) / 60;
    int s = secs % 60;
    g_snprintf(out, outlen, "UPTIME %02d:%02d:%02d", h, m, s);
}

/* ---------------------------------------------------------- */
/* Parse a single /proc/[pid]/stat file for state + utime/stime  */
/* ---------------------------------------------------------- */
static gboolean parse_proc_stat(int pid, char *out_state, long *utime, long *stime) {
    char path[64];
    char buf[1024];
    g_snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    if (!read_file(path, buf, sizeof(buf))) return FALSE;

    char *paren = strrchr(buf, ')');
    if (!paren) return FALSE;
    paren += 2; /* skip ") " */

    char state = '?';
    long ut = 0, st = 0;
    int matched = sscanf(paren,
        "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld",
        &state, &ut, &st);
    if (matched < 3) return FALSE;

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
        while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) buf[--len] = '\0';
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
    if (!read_file(path, buf, sizeof(buf))) return 0;

    gulong rss = 0;
    char *line = strtok(buf, "\n");
    while (line) {
        if (sscanf(line, "VmRSS: %lu kB", &rss) == 1) break;
        line = strtok(NULL, "\n");
    }
    return rss;
}

/* ---------------------------------------------------------- */
/* Human friendly state letter -> word                          */
/* ---------------------------------------------------------- */
static const char *state_word(char c) {
    switch (c) {
        case 'R': return "RUNNING";
        case 'S': return "SLEEPING";
        case 'D': return "DISK-WAIT";
        case 'Z': return "ZOMBIE";
        case 'T': return "STOPPED";
        case 't': return "TRACED";
        case 'X': return "DEAD";
        case 'I': return "IDLE";
        default:  return "UNKNOWN";
    }
}

/* ---------------------------------------------------------- */
/* Refresh the whole process table                               */
/* ---------------------------------------------------------- */
static gboolean refresh_processes(gpointer user_data) {
    (void) user_data;

    /* --- system-wide stats --- */
    double cpu_pct = read_cpu_percent();
    gulong mem_total_kb = 0, mem_avail_kb = 0;
    double mem_pct = read_mem_percent(&mem_total_kb, &mem_avail_kb);

    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(cpu_bar), cpu_pct / 100.0);
    char cpu_txt[32];
    g_snprintf(cpu_txt, sizeof(cpu_txt), "CPU %.1f%%", cpu_pct);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(cpu_bar), cpu_txt);

    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(mem_bar), mem_pct / 100.0);
    char mem_txt[48];
    g_snprintf(mem_txt, sizeof(mem_txt), "MEM %.1f%% (%.1f/%.1f GB)",
               mem_pct,
               (double)(mem_total_kb - mem_avail_kb) / (1024.0 * 1024.0),
               (double)mem_total_kb / (1024.0 * 1024.0));
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(mem_bar), mem_txt);

    char up_str[64];
    read_uptime_str(up_str, sizeof(up_str));
    gtk_label_set_text(GTK_LABEL(uptime_label), up_str);

    /* --- clock --- */
    time_t now_t = time(NULL);
    struct tm *tmv = localtime(&now_t);
    char clock_str[64];
    strftime(clock_str, sizeof(clock_str), "%H:%M:%S", tmv);
    gtk_label_set_text(GTK_LABEL(clock_label), clock_str);

    /* --- elapsed time for per-process cpu% calc --- */
    gint64 now_us = g_get_monotonic_time();
    double elapsed_sec = (prev_sample_us > 0) ? (now_us - prev_sample_us) / 1e6 : 1.0;
    if (elapsed_sec <= 0.0) elapsed_sec = 1.0;
    prev_sample_us = now_us;

    long clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0) clk_tck = 100;

    GHashTable *new_prev_ticks = g_hash_table_new(g_direct_hash, g_direct_equal);

    gtk_list_store_clear(store);

    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return TRUE;

    struct dirent *entry;
    int count = 0;

    while ((entry = readdir(proc_dir)) != NULL) {
        if (!isdigit((unsigned char) entry->d_name[0])) continue;
        int pid = atoi(entry->d_name);
        if (pid <= 0) continue;

        char state = '?';
        long utime = 0, stime = 0;
        if (!parse_proc_stat(pid, &state, &utime, &stime)) continue;

        char name[256];
        read_proc_name(pid, name, sizeof(name));

        char stat_path[64];
        g_snprintf(stat_path, sizeof(stat_path), "/proc/%d", pid);
        struct stat st;
        uid_t owner_uid = 0;
        if (stat(stat_path, &st) == 0) owner_uid = st.st_uid;
        const char *user = username_for_uid(owner_uid);

        long total_ticks = utime + stime;
        gpointer key = GINT_TO_POINTER(pid);
        gpointer prev_val = g_hash_table_lookup(prev_proc_ticks, key);
        long prev_ticks = prev_val ? GPOINTER_TO_INT(prev_val) : total_ticks;

        double cpu_percent = 0.0;
        if (prev_val) {
            long delta_ticks = total_ticks - prev_ticks;
            if (delta_ticks < 0) delta_ticks = 0;
            cpu_percent = 100.0 * ((double)delta_ticks / (double)clk_tck) / elapsed_sec;
        }
        g_hash_table_insert(new_prev_ticks, key, GINT_TO_POINTER((int) total_ticks));

        gulong rss_kb = read_proc_rss_kb(pid);
        double mem_proc_pct = (mem_total_kb > 0) ? (100.0 * rss_kb / (double) mem_total_kb) : 0.0;

        char cpu_col[16];
        g_snprintf(cpu_col, sizeof(cpu_col), "%.1f%%", CLAMP(cpu_percent, 0.0, 999.0));
        char mem_col[16];
        g_snprintf(mem_col, sizeof(mem_col), "%.2f%%", mem_proc_pct);

        GtkTreeIter iter;
        gtk_list_store_append(store, &iter);
        gtk_list_store_set(store, &iter,
            COL_PID, pid,
            COL_NAME, name,
            COL_USER, user,
            COL_STATE, state_word(state),
            COL_CPU_TEXT, cpu_col,
            COL_MEM_TEXT, mem_col,
            COL_CPU_VAL, cpu_percent,
            COL_MEM_VAL, mem_proc_pct,
            -1);

        count++;
    }
    closedir(proc_dir);

    if (prev_proc_ticks) g_hash_table_destroy(prev_proc_ticks);
    prev_proc_ticks = new_prev_ticks;

    char count_str[64];
    g_snprintf(count_str, sizeof(count_str), "%d PROCESSES TRACKED", count);
    gtk_label_set_text(GTK_LABEL(proc_count_label), count_str);

    return G_SOURCE_CONTINUE;
}

/* ---------------------------------------------------------- */
/* Search filter                                                 */
/* ---------------------------------------------------------- */
static gboolean filter_visible_func(GtkTreeModel *model, GtkTreeIter *iter, gpointer data) {
    (void) data;
    const char *query = gtk_entry_get_text(GTK_ENTRY(search_entry));
    if (!query || query[0] == '\0') return TRUE;

    gchar *name = NULL;
    gint pid = 0;
    gtk_tree_model_get(model, iter, COL_NAME, &name, COL_PID, &pid, -1);

    gboolean visible = FALSE;
    if (name) {
        gchar *name_lower = g_ascii_strdown(name, -1);
        gchar *query_lower = g_ascii_strdown(query, -1);
        if (strstr(name_lower, query_lower) != NULL) visible = TRUE;

        char pid_str[16];
        g_snprintf(pid_str, sizeof(pid_str), "%d", pid);
        if (strstr(pid_str, query) != NULL) visible = TRUE;

        g_free(name_lower);
        g_free(query_lower);
        g_free(name);
    }
    return visible;
}

static void on_search_changed(GtkEditable *editable, gpointer data) {
    (void) editable; (void) data;
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(filter_model));
}

/* ---------------------------------------------------------- */
/* Kill selected process                                          */
/* ---------------------------------------------------------- */
static void on_terminate_clicked(GtkButton *button, gpointer data) {
    (void) button; (void) data;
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

    if (kill((pid_t) pid, SIGTERM) == 0) {
        char msg[128];
        g_snprintf(msg, sizeof(msg), ">> SIGTERM SENT TO [%d] %s", pid, name ? name : "?");
        gtk_label_set_text(GTK_LABEL(status_label), msg);
    } else {
        char msg[160];
        g_snprintf(msg, sizeof(msg), ">> ACCESS DENIED — CANNOT TERMINATE [%d] %s", pid, name ? name : "?");
        gtk_label_set_text(GTK_LABEL(status_label), msg);
    }
    g_free(name);
}

/* ---------------------------------------------------------- */
/* Column helper                                                  */
/* ---------------------------------------------------------- */
static void add_text_column(GtkWidget *tv, const char *title, int model_col, gboolean expand) {
    GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
    g_object_set(renderer, "xalign", 0.0, NULL);
    GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
        title, renderer, "text", model_col, NULL);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_column_set_sort_column_id(col, model_col);
    if (expand) gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(tv), col);
}

/* ---------------------------------------------------------- */
/* Build the CSS provider                                         */
/* ---------------------------------------------------------- */
static void load_css(void) {
    GtkCssProvider *provider = gtk_css_provider_new();
    GError *error = NULL;
    gtk_css_provider_load_from_path(provider, "style.css", &error);
    if (error) {
        g_printerr("CSS load warning: %s\n", error->message);
        g_error_free(error);
    }
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

/* ---------------------------------------------------------- */
/* Activate                                                       */
/* ---------------------------------------------------------- */
static void activate(GtkApplication *app, gpointer user_data) {
    (void) user_data;

    prev_proc_ticks = g_hash_table_new(g_direct_hash, g_direct_equal);
    uid_name_cache = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

    GtkWidget *window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "NEXUS MONITOR // root@system");
    gtk_window_set_default_size(GTK_WINDOW(window), 1150, 740);
    gtk_style_context_add_class(gtk_widget_get_style_context(window), "cyber-window");

    /* root_box spacing + border creates the visible gaps between floating
       glass panels, letting the gradient background show through */
    GtkWidget *root_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_container_set_border_width(GTK_CONTAINER(root_box), 18);
    gtk_container_add(GTK_CONTAINER(window), root_box);

    /* ---- Header (glass panel) ---- */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(header), "glass-panel");
    gtk_style_context_add_class(gtk_widget_get_style_context(header), "glass-header");
    gtk_container_set_border_width(GTK_CONTAINER(header), 20);

    GtkWidget *title_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *badge = gtk_label_new("\xE2\x97\x89");  /* glowing dot */
    gtk_style_context_add_class(gtk_widget_get_style_context(badge), "glass-live-dot");
    GtkWidget *title_label = gtk_label_new("N E X U S   M O N I T O R");
    gtk_style_context_add_class(gtk_widget_get_style_context(title_label), "cyber-title");
    gtk_widget_set_halign(title_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(title_row), badge, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(title_row), title_label, FALSE, FALSE, 0);

    GtkWidget *subtitle_label = gtk_label_new("LIVE PROCESS SURVEILLANCE  ·  ENCRYPTED LOCALHOST FEED");
    gtk_style_context_add_class(gtk_widget_get_style_context(subtitle_label), "cyber-subtitle");
    gtk_widget_set_halign(subtitle_label, GTK_ALIGN_START);

    gtk_box_pack_start(GTK_BOX(header), title_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), subtitle_label, FALSE, FALSE, 0);

    /* stats row — each stat lives in its own frosted glass chip */
    GtkWidget *stats_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_set_margin_top(stats_row, 16);

    GtkWidget *cpu_chip = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(cpu_chip), "glass-chip");
    gtk_container_set_border_width(GTK_CONTAINER(cpu_chip), 10);
    gtk_widget_set_hexpand(cpu_chip, TRUE);
    GtkWidget *cpu_chip_label = gtk_label_new("CPU LOAD");
    gtk_style_context_add_class(gtk_widget_get_style_context(cpu_chip_label), "glass-chip-title");
    gtk_widget_set_halign(cpu_chip_label, GTK_ALIGN_START);
    cpu_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(cpu_bar), TRUE);
    gtk_widget_set_hexpand(cpu_bar, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(cpu_bar), "cyber-bar");
    gtk_style_context_add_class(gtk_widget_get_style_context(cpu_bar), "bar-cyan");
    gtk_box_pack_start(GTK_BOX(cpu_chip), cpu_chip_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(cpu_chip), cpu_bar, FALSE, FALSE, 0);

    GtkWidget *mem_chip = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(mem_chip), "glass-chip");
    gtk_container_set_border_width(GTK_CONTAINER(mem_chip), 10);
    gtk_widget_set_hexpand(mem_chip, TRUE);
    GtkWidget *mem_chip_label = gtk_label_new("MEMORY");
    gtk_style_context_add_class(gtk_widget_get_style_context(mem_chip_label), "glass-chip-title");
    gtk_widget_set_halign(mem_chip_label, GTK_ALIGN_START);
    mem_bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(mem_bar), TRUE);
    gtk_widget_set_hexpand(mem_bar, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(mem_bar), "cyber-bar");
    gtk_style_context_add_class(gtk_widget_get_style_context(mem_bar), "bar-purple");
    gtk_box_pack_start(GTK_BOX(mem_chip), mem_chip_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mem_chip), mem_bar, FALSE, FALSE, 0);

    GtkWidget *clock_chip = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(clock_chip), "glass-chip");
    gtk_container_set_border_width(GTK_CONTAINER(clock_chip), 10);
    gtk_widget_set_valign(clock_chip, GTK_ALIGN_CENTER);
    clock_label = gtk_label_new("00:00:00");
    gtk_style_context_add_class(gtk_widget_get_style_context(clock_label), "cyber-clock");
    uptime_label = gtk_label_new("UPTIME 00:00:00");
    gtk_style_context_add_class(gtk_widget_get_style_context(uptime_label), "cyber-stat-label");
    gtk_box_pack_start(GTK_BOX(clock_chip), clock_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(clock_chip), uptime_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(stats_row), cpu_chip, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats_row), mem_chip, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(stats_row), clock_chip, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(header), stats_row, FALSE, FALSE, 0);

    /* toolbar row: search + terminate + count, inside its own glass chip */
    GtkWidget *tool_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(tool_row), "glass-chip");
    gtk_container_set_border_width(GTK_CONTAINER(tool_row), 10);
    gtk_widget_set_margin_top(tool_row, 12);

    GtkWidget *prompt_label = gtk_label_new("root@nexus:~$ grep");
    gtk_style_context_add_class(gtk_widget_get_style_context(prompt_label), "cyber-prompt");

    search_entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search_entry), "filter by name or pid...");
    gtk_style_context_add_class(gtk_widget_get_style_context(search_entry), "cyber-entry");
    gtk_widget_set_hexpand(search_entry, TRUE);
    g_signal_connect(search_entry, "changed", G_CALLBACK(on_search_changed), NULL);

    GtkWidget *terminate_btn = gtk_button_new_with_label("TERMINATE");
    gtk_style_context_add_class(gtk_widget_get_style_context(terminate_btn), "cyber-danger-btn");
    g_signal_connect(terminate_btn, "clicked", G_CALLBACK(on_terminate_clicked), NULL);

    proc_count_label = gtk_label_new("0 PROCESSES TRACKED");
    gtk_style_context_add_class(gtk_widget_get_style_context(proc_count_label), "cyber-stat-label");

    gtk_box_pack_start(GTK_BOX(tool_row), prompt_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tool_row), search_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(tool_row), terminate_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tool_row), proc_count_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(header), tool_row, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(root_box), header, FALSE, FALSE, 0);

    /* ---- Process table ---- */
    store = gtk_list_store_new(N_COLUMNS,
        G_TYPE_INT,     /* PID */
        G_TYPE_STRING,  /* NAME */
        G_TYPE_STRING,  /* USER */
        G_TYPE_STRING,  /* STATE */
        G_TYPE_STRING,  /* CPU TEXT */
        G_TYPE_STRING,  /* MEM TEXT */
        G_TYPE_DOUBLE,  /* CPU VAL */
        G_TYPE_DOUBLE); /* MEM VAL */

    filter_model = gtk_tree_model_filter_new(GTK_TREE_MODEL(store), NULL);
    gtk_tree_model_filter_set_visible_func(
        GTK_TREE_MODEL_FILTER(filter_model), filter_visible_func, NULL, NULL);

    sort_model = gtk_tree_model_sort_new_with_model(filter_model);
    gtk_tree_sortable_set_sort_column_id(
        GTK_TREE_SORTABLE(sort_model), COL_CPU_VAL, GTK_SORT_DESCENDING);

    tree_view = gtk_tree_view_new_with_model(sort_model);
    gtk_style_context_add_class(gtk_widget_get_style_context(tree_view), "cyber-tree");
    gtk_tree_view_set_rules_hint(GTK_TREE_VIEW(tree_view), TRUE);
    gtk_tree_view_set_enable_search(GTK_TREE_VIEW(tree_view), FALSE);

    add_text_column(tree_view, "PID",     COL_PID,   FALSE);
    add_text_column(tree_view, "PROCESS", COL_NAME,  TRUE);
    add_text_column(tree_view, "USER",    COL_USER,  FALSE);
    add_text_column(tree_view, "STATE",   COL_STATE, FALSE);
    add_text_column(tree_view, "CPU",     COL_CPU_TEXT, FALSE);
    add_text_column(tree_view, "MEM",     COL_MEM_TEXT, FALSE);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll), tree_view);
    gtk_widget_set_vexpand(scroll, TRUE);

    GtkWidget *table_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(table_wrap), "glass-panel");
    gtk_style_context_add_class(gtk_widget_get_style_context(table_wrap), "cyber-table-wrap");
    gtk_container_set_border_width(GTK_CONTAINER(table_wrap), 14);
    gtk_box_pack_start(GTK_BOX(table_wrap), scroll, TRUE, TRUE, 0);

    gtk_box_pack_start(GTK_BOX(root_box), table_wrap, TRUE, TRUE, 0);

    /* ---- Status bar (glass panel) ---- */
    GtkWidget *status_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(status_bar), "glass-panel");
    gtk_style_context_add_class(gtk_widget_get_style_context(status_bar), "cyber-statusbar");
    gtk_container_set_border_width(GTK_CONTAINER(status_bar), 10);

    status_label = gtk_label_new(">> SYSTEM NOMINAL — AWAITING INPUT_");
    gtk_style_context_add_class(gtk_widget_get_style_context(status_label), "cyber-status-text");
    gtk_widget_set_halign(status_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(status_bar), status_label, TRUE, TRUE, 0);

    gtk_box_pack_start(GTK_BOX(root_box), status_bar, FALSE, FALSE, 0);

    /* Kick off periodic refresh */
    refresh_processes(NULL);
    g_timeout_add(1500, refresh_processes, NULL);

    gtk_widget_show_all(window);
}

int main(int argc, char **argv) {
    load_css();
    GtkApplication *app = gtk_application_new("com.nexus.monitor", G_APPLICATION_FLAGS_NONE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
