#include "globe.h"
#include <cairo.h>
#include <glib.h>
#include <math.h>

/* ---------- config ---------- */
#define GLOBE_STEP_DEG 10.0
#define GLOBE_FPS_MS 66
#define GLOBE_BUCKETS 6

/* ---------- state ---------- */
typedef struct {
  double angle;
  double tilt;
  guint timer_id;
} GlobeState;

/* ---------- projection ---------- */
static void project_point(double lat, double lon, double angle, double tilt,
                          double r, double cx, double cy, double *sx,
                          double *sy, double *depth) {
  double lat_r = lat * G_PI / 180.0;
  double lon_r = (lon * G_PI / 180.0) + angle;

  double x = r * cos(lat_r) * cos(lon_r);
  double y = r * sin(lat_r);
  double z = r * cos(lat_r) * sin(lon_r);

  double y2 = y * cos(tilt) - z * sin(tilt);
  double z2 = y * sin(tilt) + z * cos(tilt);

  *sx = cx + x;
  *sy = cy - y2;
  *depth = z2 / r;
}

/* ---------- color ---------- */
static void set_color(cairo_t *cr, double depth) {
  double t = (depth + 1.0) / 2.0;
  cairo_set_source_rgba(cr, 0.0, 0.4 + 0.6 * t, 0.5 + 0.5 * t, 0.15 + 0.85 * t);
}

/* ---------- batched lines: one stroke per depth bucket ---------- */
static void draw_line(cairo_t *cr, double *x, double *y, double *d, int n,
                      int bucket) {
  for (int i = 0; i < n - 1; i++) {
    double t = ((d[i] + d[i + 1]) / 2.0 + 1.0) / 2.0;
    int k = CLAMP((int)(t * GLOBE_BUCKETS), 0, GLOBE_BUCKETS - 1);
    if (k != bucket)
      continue;
    cairo_move_to(cr, x[i], y[i]);
    cairo_line_to(cr, x[i + 1], y[i + 1]);
  }
}

/* ---------- globe render ---------- */
static void draw_globe(cairo_t *cr, int w, int h, double angle, double tilt) {
  double cx = w / 2.0;
  double cy = h / 2.0;

  /* ✅ FULL RESPONSIVE RADIUS */
  double r = (w < h ? w : h) * 0.45;

  /* background sphere */
  cairo_set_source_rgba(cr, 0, 0.05, 0.06, 0.65);
  cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
  cairo_fill(cr);

  cairo_set_line_width(cr, 1.0);

  int n = 360 / GLOBE_STEP_DEG + 1;
  double x[128], y[128], d[128];

  for (int k = 0; k < GLOBE_BUCKETS; k++) {
    /* latitude lines */
    for (double lat = -80; lat <= 80; lat += 20) {
      for (int i = 0; i < n; i++)
        project_point(lat, i * GLOBE_STEP_DEG, angle, tilt, r, cx, cy, &x[i],
                      &y[i], &d[i]);
      draw_line(cr, x, y, d, n, k);
    }

    /* longitude lines: -90..90 only, lon+180 covers the other half */
    int m = 180 / GLOBE_STEP_DEG + 1;
    for (double lon = 0; lon < 360; lon += 20) {
      for (int i = 0; i < m; i++)
        project_point(-90 + i * GLOBE_STEP_DEG, lon, angle, tilt, r, cx, cy,
                      &x[i], &y[i], &d[i]);
      draw_line(cr, x, y, d, m, k);
    }

    set_color(cr, (k + 0.5) / GLOBE_BUCKETS * 2.0 - 1.0);
    cairo_stroke(cr);
  }
}

/* ---------- GTK draw ---------- */
static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer data) {
  GlobeState *s = data;
  GtkAllocation a;
  gtk_widget_get_allocation(w, &a);

  if (a.width < 10 || a.height < 10)
    return FALSE;

  cairo_set_source_rgba(cr, 0, 0, 0, 0);
  cairo_paint(cr);

  draw_globe(cr, a.width, a.height, s->angle, s->tilt);
  return FALSE;
}

/* ---------- animation tick ---------- */
static gboolean on_tick(gpointer data) {
  GtkWidget *w = data;
  GlobeState *s = g_object_get_data(G_OBJECT(w), "globe-state");

  /* minimized ya hidden ho to draw mat karo */
  GdkWindow *top = gtk_widget_get_window(gtk_widget_get_toplevel(w));
  if (!gtk_widget_get_mapped(w) ||
      (top && (gdk_window_get_state(top) & GDK_WINDOW_STATE_ICONIFIED)))
    return G_SOURCE_CONTINUE;

  s->angle += 0.024;
  if (s->angle > 2 * G_PI)
    s->angle -= 2 * G_PI;

  gtk_widget_queue_draw(w);
  return G_SOURCE_CONTINUE;
}

/* ---------- cleanup ---------- */
static void on_destroy(GtkWidget *w, gpointer data) {
  GlobeState *s = data;
  if (s->timer_id)
    g_source_remove(s->timer_id);
  g_free(s);
}

/* ---------- PUBLIC WIDGET ---------- */
GtkWidget *globe_widget_new(void) {
  GtkWidget *area = gtk_drawing_area_new();

  GlobeState *s = g_new0(GlobeState, 1);
  s->angle = 0.0;
  s->tilt = 0.35;

  g_object_set_data(G_OBJECT(area), "globe-state", s);

  g_signal_connect(area, "draw", G_CALLBACK(on_draw), s);
  g_signal_connect(area, "destroy", G_CALLBACK(on_destroy), s);

  if (!g_getenv("NO_ANIM"))
    s->timer_id = g_timeout_add(GLOBE_FPS_MS, on_tick, area);

  /* ✅ FULL RESIZE SUPPORT */
  gtk_widget_set_hexpand(area, TRUE);
  gtk_widget_set_vexpand(area, TRUE);
  gtk_widget_set_halign(area, GTK_ALIGN_FILL);
  gtk_widget_set_valign(area, GTK_ALIGN_FILL);

  return area;
}
