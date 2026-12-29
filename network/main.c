#include <gtk/gtk.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------- Config ---------------- */
#define TIMER_MS 80      /* animation tick */
#define STATS_EVERY_N 6  /* read /proc/net/dev every N ticks (~480ms) */
#define IFACE_EVERY_N 12 /* refresh interface table every N ticks   */
#define HISTORY_LEN 140
#define MAX_LAYERS 60
#define LAYER_ROWS 7
#define LAYER_SPEED 4.2
#define SPAWN_EVERY_N 3

/* Neon palette */
#define COL_BG_R 0.01
#define COL_BG_G 0.03
#define COL_BG_B 0.02
#define COL_GRID_A 0.06
#define COL_GREEN_R 0.02
#define COL_GREEN_G 1.00
#define COL_GREEN_B 0.34
#define COL_CYAN_R 0.15
#define COL_CYAN_G 0.85
#define COL_CYAN_B 1.00

typedef struct {
  char text[96];
  double x;
  int row;
  gboolean active;
  gboolean is_cyan;
} LayerItem;

typedef struct {
  GtkWidget *window;
  GtkWidget *wave_area;
  GtkWidget *layer_area;
  GtkWidget *lbl_rx;
  GtkWidget *lbl_tx;
  GtkWidget *lbl_clock;
  GtkListStore *iface_store;

  double rx_hist[HISTORY_LEN];
  double tx_hist[HISTORY_LEN];

  guint64 last_rx;
  guint64 last_tx;
  gboolean have_last;

  LayerItem layers[MAX_LAYERS];

  guint tick;
} AppData;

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

/* ---------------- Helpers ---------------- */

static const char *HEX_CHARS = "0123456789ABCDEF";
static const char *SAMPLE_WORDS[] = {
    "SYN",     "ACK",       "PSH",   "FIN",    "RST",     "TCP",     "UDP",
    "TLSv1.3", "HANDSHAKE", "ROUTE", "PING",   "AUTH_OK", "DECRYPT", "PACKET",
    "NODE",    "RELAY",     "PROXY", "SECURE", "TRACE",   "LATENCY"};

static void gen_hex_line(char *buf, size_t len) {
  size_t n = 6 + (rand() % 10);
  size_t pos = 0;
  for (size_t i = 0; i < n && pos + 3 < len; i++) {
    buf[pos++] = HEX_CHARS[rand() % 16];
    buf[pos++] = HEX_CHARS[rand() % 16];
    buf[pos++] = ' ';
  }
  buf[pos] = '\0';
}

static void gen_packet_line(char *buf, size_t len) {
  int a = rand() % 255, b = rand() % 255, c = rand() % 255, d = rand() % 255;
  int port = 1024 + (rand() % 60000);
  const char *word =
      SAMPLE_WORDS[rand() % (sizeof(SAMPLE_WORDS) / sizeof(SAMPLE_WORDS[0]))];
  snprintf(buf, len, "[%d.%d.%d.%d:%d] >> %s", a, b, c, d, port, word);
}

static void gen_layer_text(char *buf, size_t len) {
  if (rand() % 2 == 0)
    gen_packet_line(buf, len);
  else
    gen_hex_line(buf, len);
}

/* Read total rx/tx bytes across all real interfaces from /proc/net/dev */
static gboolean read_net_totals(guint64 *rx_out, guint64 *tx_out) {
  FILE *f = fopen("/proc/net/dev", "r");
  if (!f)
    return FALSE;
  char line[512];
  guint64 rx_total = 0, tx_total = 0;
  int line_no = 0;
  while (fgets(line, sizeof(line), f)) {
    line_no++;
    if (line_no <= 2)
      continue; /* skip header lines */
    char *colon = strchr(line, ':');
    if (!colon)
      continue;
    *colon = '\0';
    char iface[64];
    sscanf(line, "%63s", iface);
    if (strcmp(iface, "lo") == 0)
      continue;

    guint64 rx_bytes = 0, tx_bytes = 0;
    guint64 dummy;
    /* Receive: bytes packets errs drop fifo frame compressed multicast */
    /* Transmit: bytes packets errs drop fifo colls carrier compressed */
    sscanf(colon + 1,
           "%llu %llu %llu %llu %llu %llu %llu %llu "
           "%llu",
           (unsigned long long *)&rx_bytes, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&tx_bytes);
    rx_total += rx_bytes;
    tx_total += tx_bytes;
  }
  fclose(f);
  *rx_out = rx_total;
  *tx_out = tx_total;
  return TRUE;
}

static void format_rate(double bytes_per_sec, char *out, size_t len) {
  if (bytes_per_sec > 1024.0 * 1024.0)
    snprintf(out, len, "%.2f MB/s", bytes_per_sec / (1024.0 * 1024.0));
  else if (bytes_per_sec > 1024.0)
    snprintf(out, len, "%.2f KB/s", bytes_per_sec / 1024.0);
  else
    snprintf(out, len, "%.0f B/s", bytes_per_sec);
}

/* ---------------- Real interface status (NEW) ----------------
 * Reads the actual kernel-reported link state from
 * /sys/class/net/<iface>/operstate instead of hardcoding "ONLINE".
 * Possible kernel values: "up", "down", "dormant", "unknown", "notpresent".
 * We map those to a display label + a color for the UI.
 */
static void get_iface_status(const char *iface, char *status_out,
                             size_t status_len, char *color_out,
                             size_t color_len) {
  char path[256];
  snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", iface);

  gchar *contents = NULL;
  gsize length = 0;

  if (g_file_get_contents(path, &contents, &length, NULL) && contents) {
    /* strip trailing newline/whitespace */
    for (gsize i = 0; i < length; i++) {
      if (contents[i] == '\n' || contents[i] == '\r') {
        contents[i] = '\0';
        break;
      }
    }

    if (g_strcmp0(contents, "up") == 0) {
      snprintf(status_out, status_len, "ONLINE");
      snprintf(color_out, color_len, "#06ff57"); /* neon green */
    } else if (g_strcmp0(contents, "down") == 0) {
      snprintf(status_out, status_len, "OFFLINE");
      snprintf(color_out, color_len, "#ff2e4d"); /* red */
    } else if (g_strcmp0(contents, "dormant") == 0) {
      snprintf(status_out, status_len, "DORMANT");
      snprintf(color_out, color_len, "#ffb020"); /* amber */
    } else {
      snprintf(status_out, status_len, "UNKNOWN");
      snprintf(color_out, color_len, "#7a7a7a"); /* grey */
    }
    g_free(contents);
  } else {
    /* Loopback and some virtual ifaces have no operstate we can trust;
     * fall back to a neutral state instead of pretending it's online. */
    snprintf(status_out, status_len, "UNKNOWN");
    snprintf(color_out, color_len, "#7a7a7a");
  }
}

/* ---------------- Drawing: grid background ---------------- */
static void draw_grid(cairo_t *cr, int w, int h, int step) {
  cairo_set_source_rgba(cr, COL_GREEN_R, COL_GREEN_G, COL_GREEN_B, COL_GRID_A);
  cairo_set_line_width(cr, 1.0);
  for (int x = 0; x < w; x += step) {
    cairo_move_to(cr, x + 0.5, 0);
    cairo_line_to(cr, x + 0.5, h);
  }
  for (int y = 0; y < h; y += step) {
    cairo_move_to(cr, 0, y + 0.5);
    cairo_line_to(cr, w, y + 0.5);
  }
  cairo_stroke(cr);
}

/* ---------------- Drawing: waveform ---------------- */
static gboolean on_draw_wave(GtkWidget *widget, cairo_t *cr, gpointer data) {
  AppData *app = (AppData *)data;
  GtkAllocation alloc;
  gtk_widget_get_allocation(widget, &alloc);
  int w = alloc.width, h = alloc.height;

  /* background */
  cairo_set_source_rgb(cr, COL_BG_R, COL_BG_G, COL_BG_B);
  cairo_paint(cr);
  draw_grid(cr, w, h, 24);

  /* find max for scale */
  double maxv = 1.0;
  for (int i = 0; i < HISTORY_LEN; i++) {
    if (app->rx_hist[i] > maxv)
      maxv = app->rx_hist[i];
    if (app->tx_hist[i] > maxv)
      maxv = app->tx_hist[i];
  }

  double step_x = (double)w / (HISTORY_LEN - 1);

  /* draw filled waveform helper (inline, twice: rx=green, tx=cyan) */
  for (int pass = 0; pass < 2; pass++) {
    double *hist = pass == 0 ? app->rx_hist : app->tx_hist;
    double r = pass == 0 ? COL_GREEN_R : COL_CYAN_R;
    double g = pass == 0 ? COL_GREEN_G : COL_CYAN_G;
    double b = pass == 0 ? COL_GREEN_B : COL_CYAN_B;

    cairo_move_to(cr, 0, h);
    for (int i = 0; i < HISTORY_LEN; i++) {
      double val = hist[i] / maxv;
      double y = h - (val * (h - 20)) - 6;
      cairo_line_to(cr, i * step_x, y);
    }
    cairo_line_to(cr, w, h);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, r, g, b, 0.12);
    cairo_fill_preserve(cr);

    cairo_set_source_rgba(cr, r, g, b, 0.9);
    cairo_set_line_width(cr, 1.8);
    cairo_new_path(cr);
    for (int i = 0; i < HISTORY_LEN; i++) {
      double val = hist[i] / maxv;
      double y = h - (val * (h - 20)) - 6;
      if (i == 0)
        cairo_move_to(cr, i * step_x, y);
      else
        cairo_line_to(cr, i * step_x, y);
    }
    cairo_stroke(cr);
  }

  /* thin border */
  cairo_set_source_rgba(cr, COL_GREEN_R, COL_GREEN_G, COL_GREEN_B, 0.5);
  cairo_set_line_width(cr, 1.0);
  cairo_rectangle(cr, 0.5, 0.5, w - 1, h - 1);
  cairo_stroke(cr);

  return FALSE;
}

/* ---------------- Drawing: scrolling data layers ---------------- */
static gboolean on_draw_layers(GtkWidget *widget, cairo_t *cr, gpointer data) {
  AppData *app = (AppData *)data;
  GtkAllocation alloc;
  gtk_widget_get_allocation(widget, &alloc);
  int w = alloc.width, h = alloc.height;

  cairo_set_source_rgb(cr, COL_BG_R, COL_BG_G, COL_BG_B);
  cairo_paint(cr);
  draw_grid(cr, w, h, 20);

  double row_h = (double)h / LAYER_ROWS;

  cairo_select_font_face(cr, "Monospace", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, 13.0);

  for (int i = 0; i < MAX_LAYERS; i++) {
    LayerItem *l = &app->layers[i];
    if (!l->active)
      continue;

    double y = l->row * row_h + row_h * 0.7;

    /* fade near left edge for a "dissolving into the void" feel */
    double alpha = 0.9;
    if (l->x < 60)
      alpha = 0.9 * (l->x / 60.0);
    if (alpha < 0)
      alpha = 0;

    if (l->is_cyan)
      cairo_set_source_rgba(cr, COL_CYAN_R, COL_CYAN_G, COL_CYAN_B, alpha);
    else
      cairo_set_source_rgba(cr, COL_GREEN_R, COL_GREEN_G, COL_GREEN_B, alpha);

    cairo_move_to(cr, l->x, y);
    cairo_show_text(cr, l->text);
  }

  /* scanning vertical line effect */
  static double scan_x = 0;
  scan_x += 1.5;
  if (scan_x > w)
    scan_x = 0;
  cairo_set_source_rgba(cr, COL_GREEN_R, COL_GREEN_G, COL_GREEN_B, 0.10);
  cairo_set_line_width(cr, 2.0);
  cairo_move_to(cr, scan_x, 0);
  cairo_line_to(cr, scan_x, h);
  cairo_stroke(cr);

  cairo_set_source_rgba(cr, COL_GREEN_R, COL_GREEN_G, COL_GREEN_B, 0.5);
  cairo_set_line_width(cr, 1.0);
  cairo_rectangle(cr, 0.5, 0.5, w - 1, h - 1);
  cairo_stroke(cr);

  return FALSE;
}

/* ---------------- Interface table refresh ---------------- */
/* Store layout (NEW: 6 columns instead of 4):
 *   0 iface        (string)
 *   1 rx_str       (string)
 *   2 tx_str       (string)
 *   3 status       (string)   <- now REAL, from
 * /sys/class/net/<iface>/operstate 4 status_color (string)   <- used to color
 * the STATUS cell 5 row_bg       (string)   <- alternating row background for
 * readability
 */
static void refresh_iface_table(AppData *app) {
  FILE *f = fopen("/proc/net/dev", "r");
  if (!f)
    return;

  gtk_list_store_clear(app->iface_store);

  char line[512];
  int line_no = 0;
  int row_index = 0;
  while (fgets(line, sizeof(line), f)) {
    line_no++;
    if (line_no <= 2)
      continue;
    char *colon = strchr(line, ':');
    if (!colon)
      continue;
    *colon = '\0';
    char iface[64];
    sscanf(line, "%63s", iface);

    guint64 rx_bytes = 0, tx_bytes = 0, dummy;
    sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
           (unsigned long long *)&rx_bytes, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&dummy, (unsigned long long *)&dummy,
           (unsigned long long *)&tx_bytes);

    char rx_str[32], tx_str[32];
    snprintf(rx_str, sizeof(rx_str), "%.2f MB", rx_bytes / (1024.0 * 1024.0));
    snprintf(tx_str, sizeof(tx_str), "%.2f MB", tx_bytes / (1024.0 * 1024.0));

    char status[16], status_color[16];
    get_iface_status(iface, status, sizeof(status), status_color,
                     sizeof(status_color));

    const char *row_bg = (row_index % 2 == 0) ? "#020a04" : "#050f07";

    GtkTreeIter iter;
    gtk_list_store_append(app->iface_store, &iter);
    gtk_list_store_set(app->iface_store, &iter, 0, iface, 1, rx_str, 2, tx_str,
                       3, status, 4, status_color, 5, row_bg, -1);
    row_index++;
  }
  fclose(f);
}

/* ---------------- Main tick ---------------- */
static gboolean on_tick(gpointer user_data) {
  AppData *app = (AppData *)user_data;
  app->tick++;

  /* --- stats / waveform update --- */
  if (app->tick % STATS_EVERY_N == 0) {
    guint64 rx, tx;
    if (read_net_totals(&rx, &tx)) {
      if (app->have_last) {
        double interval_sec = (STATS_EVERY_N * TIMER_MS) / 1000.0;
        double rx_rate = (double)(rx - app->last_rx) / interval_sec;
        double tx_rate = (double)(tx - app->last_tx) / interval_sec;
        if (rx < app->last_rx)
          rx_rate = 0; /* counter reset guard */
        if (tx < app->last_tx)
          tx_rate = 0;

        memmove(app->rx_hist, app->rx_hist + 1,
                sizeof(double) * (HISTORY_LEN - 1));
        memmove(app->tx_hist, app->tx_hist + 1,
                sizeof(double) * (HISTORY_LEN - 1));
        app->rx_hist[HISTORY_LEN - 1] = rx_rate;
        app->tx_hist[HISTORY_LEN - 1] = tx_rate;

        char buf[64];
        format_rate(rx_rate, buf, sizeof(buf));
        char rx_label[96];
        snprintf(rx_label, sizeof(rx_label), "DOWN: %s", buf);
        gtk_label_set_text(GTK_LABEL(app->lbl_rx), rx_label);

        format_rate(tx_rate, buf, sizeof(buf));
        char tx_label[96];
        snprintf(tx_label, sizeof(tx_label), "UP: %s", buf);
        gtk_label_set_text(GTK_LABEL(app->lbl_tx), tx_label);
      }
      app->last_rx = rx;
      app->last_tx = tx;
      app->have_last = TRUE;
    }
    gtk_widget_queue_draw(app->wave_area);
  }

  /* --- interface table --- */
  if (app->tick % IFACE_EVERY_N == 0) {
    refresh_iface_table(app);
  }

  /* --- clock --- */
  {
    GDateTime *now = g_date_time_new_now_local();
    char *s = g_date_time_format(now, "%I:%M:%S");
    char clock_buf[64];
    snprintf(clock_buf, sizeof(clock_buf), "TIME :: %s", s);
    gtk_label_set_text(GTK_LABEL(app->lbl_clock), clock_buf);
    g_free(s);
    g_date_time_unref(now);
  }

  /* --- scrolling layers: move + spawn --- */
  GtkAllocation alloc;
  gtk_widget_get_allocation(app->layer_area, &alloc);
  int w = alloc.width > 0 ? alloc.width : 600;

  for (int i = 0; i < MAX_LAYERS; i++) {
    LayerItem *l = &app->layers[i];
    if (!l->active)
      continue;
    l->x -= LAYER_SPEED;
    if (l->x < -400)
      l->active = FALSE;
  }

  if (app->tick % SPAWN_EVERY_N == 0) {
    for (int r = 0; r < LAYER_ROWS; r++) {
      if (rand() % 3 != 0)
        continue; /* not every row every spawn cycle */
      for (int i = 0; i < MAX_LAYERS; i++) {
        if (!app->layers[i].active) {
          gen_layer_text(app->layers[i].text, sizeof(app->layers[i].text));
          app->layers[i].x = w + (rand() % 100);
          app->layers[i].row = r;
          app->layers[i].is_cyan = (rand() % 3 == 0);
          app->layers[i].active = TRUE;
          break;
        }
      }
    }
  }
  gtk_widget_queue_draw(app->layer_area);

  return G_SOURCE_CONTINUE;
}

/* ---------------- CSS ---------------- */
static const char *CSS =
    "window { background-color: #000000; }"
    "label.title { color: #06ff57; font-family: monospace; font-weight: bold;"
    "  font-size: 20px; letter-spacing: 3px; }"
    "label.sub { color: #06ff57; font-family: monospace; font-size: 12px;"
    "  letter-spacing: 2px; }"
    "label.rate { color: #06ff57; font-family: monospace; font-weight: bold; "
    "font-size: 14px; }"
    "label.panel-title { color: #06ff57; font-family: monospace; font-size: "
    "11px;"
    "  letter-spacing: 2px; }"
    "frame.hud { border: 1px solid #06ff57; border-radius: 2px; }"
    "frame.hud > border { border: none; }"
    "treeview { background-color: #010402; color: #06ff57; font-family: "
    "monospace;"
    "  font-size: 12px; }"
    "treeview:selected { background-color: #06ff57; color: #001a06; }"
    "treeview.view row { min-height: 26px; }"
    "treeview header button { background-color: #001a08; color: #06ff57;"
    "  font-family: monospace; font-weight: bold; font-size: 10px; "
    "letter-spacing: 1px;"
    "  border: 1px solid #06ff57; padding: 4px 8px; }"
    "scrolledwindow { border: 1px solid #06ff57; }";

/* ---------------- Build UI ---------------- */
static GtkWidget *make_hud_frame(const char *title, GtkWidget *child) {
  GtkWidget *frame = gtk_frame_new(NULL);
  gtk_style_context_add_class(gtk_widget_get_style_context(frame), "hud");

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_container_set_border_width(GTK_CONTAINER(box), 6);

  GtkWidget *lbl = gtk_label_new(title);
  gtk_widget_set_halign(lbl, GTK_ALIGN_START);
  gtk_style_context_add_class(gtk_widget_get_style_context(lbl), "panel-title");

  gtk_box_pack_start(GTK_BOX(box), lbl, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(box), child, TRUE, TRUE, 0);
  gtk_container_add(GTK_CONTAINER(frame), box);
  return frame;
}

static void activate(GtkApplication *gtk_app, gpointer user_data) {
  AppData *app = g_new0(AppData, 1);

  /* CSS load */
  GtkCssProvider *provider = gtk_css_provider_new();
  gtk_css_provider_load_from_data(provider, CSS, -1, NULL);
  gtk_style_context_add_provider_for_screen(
      gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

  app->window = gtk_application_window_new(gtk_app);
  gtk_window_set_title(GTK_WINDOW(app->window), "NETWORK MANAGER");
  gtk_window_set_default_size(GTK_WINDOW(app->window), 400, 700);

  GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_container_set_border_width(GTK_CONTAINER(root), 12);
  gtk_container_add(GTK_CONTAINER(app->window), root);

  /* --- Header --- */
  GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *title = gtk_label_new("NETWORK MANAGER");
  gtk_style_context_add_class(gtk_widget_get_style_context(title), "title");
  gtk_box_pack_start(GTK_BOX(header), title, FALSE, FALSE, 0);

  GtkWidget *spacer = gtk_label_new("");
  gtk_box_pack_start(GTK_BOX(header), spacer, TRUE, TRUE, 0);

  app->lbl_clock = gtk_label_new("TIME :: --:--:--");
  gtk_style_context_add_class(gtk_widget_get_style_context(app->lbl_clock),
                              "sub");
  gtk_box_pack_start(GTK_BOX(header), app->lbl_clock, FALSE, FALSE, 0);

  gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

  /* --- Rate labels --- */
  GtkWidget *rate_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 20);
  app->lbl_rx = gtk_label_new("DOWN: -- B/s");
  app->lbl_tx = gtk_label_new("UP: -- B/s");
  gtk_style_context_add_class(gtk_widget_get_style_context(app->lbl_rx),
                              "rate");
  gtk_style_context_add_class(gtk_widget_get_style_context(app->lbl_tx),
                              "rate");
  gtk_box_pack_start(GTK_BOX(rate_box), app->lbl_rx, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(rate_box), app->lbl_tx, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(root), rate_box, FALSE, FALSE, 0);

  /* --- Waveform panel --- */
  app->wave_area = gtk_drawing_area_new();
  gtk_widget_set_size_request(app->wave_area, -1, 180);
  g_signal_connect(app->wave_area, "draw", G_CALLBACK(on_draw_wave), app);
  GtkWidget *wave_frame = make_hud_frame("THROUGHPUT_WAVEFORM", app->wave_area);
  gtk_box_pack_start(GTK_BOX(root), wave_frame, FALSE, FALSE, 0);

  /* --- Scrolling layer panel --- */
  app->layer_area = gtk_drawing_area_new();
  gtk_widget_set_size_request(app->layer_area, -1, 180);
  g_signal_connect(app->layer_area, "draw", G_CALLBACK(on_draw_layers), app);
  GtkWidget *layer_frame =
      make_hud_frame("DATA_STREAM :: LIVE_PACKETS", app->layer_area);
  gtk_box_pack_start(GTK_BOX(root), layer_frame, FALSE, FALSE, 0);

  /* --- Interface table (NOW REAL + RESTYLED) ---
   * 6 columns: iface, rx, tx, status, status_color, row_bg
   * status_color drives the STATUS cell's text color (foreground),
   * row_bg drives per-row background striping for readability.
   */
  app->iface_store =
      gtk_list_store_new(6, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                         G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
  GtkWidget *tree =
      gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->iface_store));
  gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(tree), TRUE);
  gtk_tree_view_set_grid_lines(GTK_TREE_VIEW(tree),
                               GTK_TREE_VIEW_GRID_LINES_HORIZONTAL);

  /* INTERFACE, RX_TOTAL, TX_TOTAL: plain text columns, striped background */
  const char *plain_cols[] = {"INTERFACE", "RX_TOTAL", "TX_TOTAL"};
  for (int i = 0; i < 3; i++) {
    GtkCellRenderer *rend = gtk_cell_renderer_text_new();
    g_object_set(rend, "xpad", 8, "ypad", 4, NULL);
    GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
        plain_cols[i], rend, "text", i, "background", 5, NULL);
    gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(tree), col);
  }

  /* STATUS: colored text (real link state) + striped background */
  {
    GtkCellRenderer *rend = gtk_cell_renderer_text_new();
    g_object_set(rend, "xpad", 8, "ypad", 4, "weight", 700, NULL);
    GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
        "STATUS", rend, "text", 3, "foreground", 4, "background", 5, NULL);
    gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(tree), col);
  }

  GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
  gtk_widget_set_size_request(scroll, -1, 150);
  gtk_container_add(GTK_CONTAINER(scroll), tree);
  GtkWidget *table_frame = make_hud_frame("INTERFACES", scroll);
  gtk_box_pack_start(GTK_BOX(root), table_frame, TRUE, TRUE, 0);
    g_signal_connect(G_OBJECT(app->window), "key-press-event", G_CALLBACK(on_window_key_press), NULL);

  /* init history buffers */
  for (int i = 0; i < HISTORY_LEN; i++) {
    app->rx_hist[i] = 0;
    app->tx_hist[i] = 0;
  }
  for (int i = 0; i < MAX_LAYERS; i++)
    app->layers[i].active = FALSE;

  refresh_iface_table(app);

  g_timeout_add(TIMER_MS, on_tick, app);

  gtk_widget_show_all(app->window);
}

int main(int argc, char **argv) {
  srand((unsigned int)time(NULL));
  GtkApplication *gtk_app =
      gtk_application_new("com.local.netmon", G_APPLICATION_FLAGS_NONE);
  g_signal_connect(gtk_app, "activate", G_CALLBACK(activate), NULL);
  int status = g_application_run(G_APPLICATION(gtk_app), argc, argv);
  g_object_unref(gtk_app);
  return status;
}
