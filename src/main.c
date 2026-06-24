/*
 * gtkantt - a small GTK4 application to create and view Gantt charts.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 gtkantt contributors
 *
 * Layout:
 *   +-----------+--------------------------+
 *   | (corner)  | ruler  (date header)     |
 *   +-----------+--------------------------+
 *   | names     | chart  (task bars)       |
 *   +-----------+--------------------------+
 *
 * The three drawing areas live in scrolled windows that share adjustments so
 * the ruler tracks the chart horizontally and the names panel tracks it
 * vertically, giving sticky header/sidebar behaviour.
 */
#include <gtk/gtk.h>
#include <cairo-pdf.h>
#include <cairo-svg.h>
#include <math.h>
#include <string.h>
#include <time.h>

#define ROW_H_DEFAULT 34        /* default task row height (App.row_h)    */
#define ROW_H_MIN     22
#define ROW_H_MAX     64
#define HEADER_H     46      /* height of the date ruler               */
#define NAMES_W      220     /* width of the task-name sidebar         */
#define BAR_PAD       5      /* vertical padding of a bar inside a row */
#define EDGE_GRAB     7      /* px from a bar edge that starts a resize*/
#define MIN_DAY_W     3.0
#define MAX_DAY_W    64.0

typedef struct {
    int       id;
    char     *name;
    char     *assignee;     /* may be "" */
    char     *description;  /* may be "" */
    GDate     start;        /* always a valid GDate */
    int       duration;     /* in days, >= 1        */
    int       progress;     /* 0..100               */
    GArray   *deps;         /* predecessor task ids (int), may be empty */
    GdkRGBA   color;
} Task;

typedef struct {
    GtkApplication     *app;
    GtkWindow          *win;
    GtkWidget          *chart_area;
    GtkWidget          *ruler_area;
    GtkWidget          *names_area;
    GtkScrolledWindow  *chart_sw;
    GtkWidget          *edit_btn;
    GtkWidget          *del_btn;
    GtkWidget          *up_btn;
    GtkWidget          *down_btn;
    GtkWidget          *detail_title;
    GtkWidget          *detail_body;
    int                 editor_w;   /* last editor size this session (0 = unset) */
    int                 editor_h;
    GtkWidget          *undo_btn;
    GtkWidget          *redo_btn;
    GPtrArray          *undo_stack; /* of char* serialized documents */
    GPtrArray          *redo_stack;
    char               *drag_snapshot;  /* pre-drag state, committed on change */
    int                 last_op;    /* for coalescing repeated edits */
    gint64              last_op_time;

    GPtrArray          *tasks;       /* of Task* */
    int                 next_id;
    double              day_width;
    int                 row_h;
    guint32             origin_jul;  /* julian day mapped to x = 0 */
    int                 total_days;

    Task               *selected;
    char               *filepath;
    gboolean            dirty;
    gboolean            quitting;

    /* drag state */
    Task               *drag_task;
    int                 drag_mode;   /* 0 none, 1 move, 2 left, 3 right */
    guint32             drag_orig_start;
    int                 drag_orig_dur;
} App;

static const char *PALETTE[] = {
    "#4e79a7", "#f28e2b", "#59a14f", "#e15759",
    "#76b7b2", "#edc948", "#b07aa1", "#ff9da7",
};
static const int PALETTE_N = G_N_ELEMENTS(PALETTE);

/* Undo operation kinds; positive kinds coalesce consecutive repeats. */
enum { UNDO_DISCRETE = 0, UNDO_NUDGE = 1, UNDO_RESIZE = 2, UNDO_PROGRESS = 3 };
static void record_undo(App *a, int op);

/* ------------------------------------------------------------------ */
/* model helpers                                                      */
/* ------------------------------------------------------------------ */

static void task_free(gpointer p)
{
    Task *t = p;
    g_free(t->name);
    g_free(t->assignee);
    g_free(t->description);
    if (t->deps) g_array_unref(t->deps);
    g_free(t);
}

static gboolean task_has_dep(const Task *t, int id)
{
    for (guint i = 0; i < t->deps->len; i++)
        if (g_array_index(t->deps, int, i) == id) return TRUE;
    return FALSE;
}

static void task_add_dep(Task *t, int id)
{
    if (id < 0 || id == t->id || task_has_dep(t, id)) return;
    g_array_append_val(t->deps, id);
}

static void task_remove_dep(Task *t, int id)
{
    for (guint i = 0; i < t->deps->len; i++)
        if (g_array_index(t->deps, int, i) == id) { g_array_remove_index(t->deps, i); return; }
}

static guint32 task_start_jul(const Task *t) { return g_date_get_julian(&t->start); }
static guint32 task_end_jul(const Task *t)   { return g_date_get_julian(&t->start) + t->duration - 1; }

static guint32 today_jul(void)
{
    GDate d;
    g_date_clear(&d, 1);
    g_date_set_time_t(&d, time(NULL));
    return g_date_get_julian(&d);
}

static void fmt_date(const GDate *d, char *buf, gsize n)
{
    static const char *M[] = { "", "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    g_snprintf(buf, n, "%s %d, %d", M[g_date_get_month(d)],
               g_date_get_day(d), g_date_get_year(d));
}

static int task_index_by_id(App *a, int id)
{
    for (guint i = 0; i < a->tasks->len; i++)
        if (((Task *)g_ptr_array_index(a->tasks, i))->id == id) return (int)i;
    return -1;
}

static Task *task_get(App *a, int id)
{
    int i = task_index_by_id(a, id);
    return i < 0 ? NULL : g_ptr_array_index(a->tasks, i);
}

/* Can `from_id` reach `target_id` by following dependency edges? Used to keep
 * the dependency graph acyclic. */
static gboolean dep_reaches(App *a, int from_id, int target_id)
{
    Task *t = task_get(a, from_id);
    if (!t) return FALSE;
    for (guint k = 0; k < t->deps->len; k++) {
        int d = g_array_index(t->deps, int, k);
        if (d == target_id || dep_reaches(a, d, target_id)) return TRUE;
    }
    return FALSE;
}

/* Count the predecessors `t` starts on or before (a causality break). When
 * `names` is given, append their markup-escaped names for display. */
static int task_conflicts(App *a, const Task *t, GString *names)
{
    int n = 0;
    for (guint k = 0; k < t->deps->len; k++) {
        Task *p = task_get(a, g_array_index(t->deps, int, k));
        if (p && task_start_jul(t) <= task_end_jul(p)) {
            if (names) {
                char *pn = g_markup_escape_text(p->name, -1);
                g_string_append_printf(names, "%s%s", n ? ", " : "", pn);
                g_free(pn);
            }
            n++;
        }
    }
    return n;
}

static double x_for_jul(App *a, guint32 jul)
{
    return ((double)jul - (double)a->origin_jul) * a->day_width;
}

static void recalc_bounds(App *a)
{
    if (a->tasks->len == 0) {
        a->origin_jul = today_jul() - 7;
        a->total_days = 35;
        return;
    }
    guint32 minj = G_MAXUINT32, maxj = 0;
    for (guint i = 0; i < a->tasks->len; i++) {
        Task *t = g_ptr_array_index(a->tasks, i);
        guint32 s = task_start_jul(t), e = task_end_jul(t);
        if (s < minj) minj = s;
        if (e > maxj) maxj = e;
    }
    a->origin_jul = minj - 3;
    a->total_days = (int)(maxj - a->origin_jul) + 1 + 3;
}

static void update_title(App *a)
{
    const char *base = a->filepath ? strrchr(a->filepath, '/') : NULL;
    base = base ? base + 1 : (a->filepath ? a->filepath : "Untitled");
    char *t = g_strdup_printf("%s%s — gtkantt", a->dirty ? "*" : "", base);
    gtk_window_set_title(a->win, t);
    g_free(t);
}

static void update_sensitivity(App *a)
{
    gboolean has = a->selected != NULL;
    gtk_widget_set_sensitive(a->edit_btn, has);
    gtk_widget_set_sensitive(a->del_btn,  has);
    if (a->up_btn) {
        int idx = has ? task_index_by_id(a, a->selected->id) : -1;
        gtk_widget_set_sensitive(a->up_btn,   idx > 0);
        gtk_widget_set_sensitive(a->down_btn, idx >= 0 && idx < (int)a->tasks->len - 1);
    }
}

/* Refresh the bottom details panel from the current selection. */
static void update_details(App *a)
{
    if (!a->detail_body) return;
    Task *t = a->selected;

    if (!t) {
        gtk_label_set_markup(GTK_LABEL(a->detail_title),
                             "<span size='large' weight='bold'>No task selected</span>");
        gtk_label_set_markup(GTK_LABEL(a->detail_body),
            "<i>Click a bar to see its details. "
            "Ctrl+click another bar to link it, Ctrl+Shift+click to unlink.</i>");
        return;
    }

    GdkRGBA c = t->color;
    char hex[8];
    g_snprintf(hex, sizeof hex, "#%02x%02x%02x",
               (int)(c.red * 255), (int)(c.green * 255), (int)(c.blue * 255));
    char *nm = g_markup_escape_text(t->name, -1);
    char *title = g_strdup_printf(
        "<span foreground='%s'>\xE2\x97\x8F</span> "
        "<span size='large' weight='bold'>%s</span>", hex, nm);
    gtk_label_set_markup(GTK_LABEL(a->detail_title), title);
    g_free(title);
    g_free(nm);

    GDate end = t->start;
    g_date_add_days(&end, t->duration - 1);
    char sbuf[32], ebuf[32];
    fmt_date(&t->start, sbuf, sizeof sbuf);
    fmt_date(&end, ebuf, sizeof ebuf);

    GString *s = g_string_new(NULL);
    if (t->assignee && *t->assignee) {
        char *as = g_markup_escape_text(t->assignee, -1);
        g_string_append_printf(s, "<b>Assignee:</b> %s    ", as);
        g_free(as);
    }
    g_string_append_printf(s,
        "<b>Start:</b> %s    <b>End:</b> %s    <b>Duration:</b> %d d    <b>Progress:</b> %d%%\n",
        sbuf, ebuf, t->duration, t->progress);

    /* predecessors (this depends on) */
    g_string_append(s, "<b>Depends on:</b> ");
    if (t->deps->len == 0) {
        g_string_append(s, "—");
    } else {
        for (guint k = 0; k < t->deps->len; k++) {
            Task *p = task_get(a, g_array_index(t->deps, int, k));
            if (!p) continue;
            char *pn = g_markup_escape_text(p->name, -1);
            g_string_append_printf(s, "%s%s", k ? ", " : "", pn);
            g_free(pn);
        }
    }
    /* successors (tasks that depend on this) */
    GString *succ = g_string_new(NULL);
    int nsucc = 0;
    for (guint i = 0; i < a->tasks->len; i++) {
        Task *o = g_ptr_array_index(a->tasks, i);
        if (task_has_dep(o, t->id)) {
            char *on = g_markup_escape_text(o->name, -1);
            g_string_append_printf(succ, "%s%s", nsucc++ ? ", " : "", on);
            g_free(on);
        }
    }
    g_string_append_printf(s, "    <b>Blocks:</b> %s", nsucc ? succ->str : "—");
    g_string_free(succ, TRUE);

    if (t->description && *t->description) {
        char *de = g_markup_escape_text(t->description, -1);
        g_string_append_printf(s, "\n<b>Notes:</b> %s", de);
        g_free(de);
    }

    GString *cf = g_string_new(NULL);
    int nc = task_conflicts(a, t, cf);
    if (nc) {
        g_string_append_printf(s,
            "\n<span foreground='#d12f2f' weight='bold'>"
            "\xE2\x9A\xA0 starts before %s finish%s</span>",
            cf->str, nc > 1 ? "" : "es");
    }
    g_string_free(cf, TRUE);

    gtk_label_set_markup(GTK_LABEL(a->detail_body), s->str);
    g_string_free(s, TRUE);
}

/* Recompute geometry, resize canvases and repaint everything. */
static void refresh_all(App *a)
{
    recalc_bounds(a);
    if (!a->chart_area) return;   /* headless (CLI export) — no widgets yet */
    int w = (int)ceil(a->total_days * a->day_width);
    int h = (int)a->tasks->len * a->row_h;
    if (w < 1) w = 1;
    if (h < a->row_h) h = a->row_h;

    gtk_drawing_area_set_content_width (GTK_DRAWING_AREA(a->chart_area), w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(a->chart_area), h);
    gtk_drawing_area_set_content_width (GTK_DRAWING_AREA(a->ruler_area), w);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(a->ruler_area), HEADER_H);
    gtk_drawing_area_set_content_width (GTK_DRAWING_AREA(a->names_area), NAMES_W);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(a->names_area), h);

    gtk_widget_queue_draw(a->chart_area);
    gtk_widget_queue_draw(a->ruler_area);
    gtk_widget_queue_draw(a->names_area);
    update_sensitivity(a);
    update_title(a);
    update_details(a);
}

static void mark_dirty(App *a)
{
    a->dirty = TRUE;
    update_title(a);
}

/* ------------------------------------------------------------------ */
/* drawing                                                            */
/* ------------------------------------------------------------------ */

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r,     r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0,          G_PI / 2);
    cairo_arc(cr, x + r,     y + h - r, r, G_PI / 2,   G_PI);
    cairo_arc(cr, x + r,     y + r,     r, G_PI,       3 * G_PI / 2);
    cairo_close_path(cr);
}

static void draw_chart(GtkDrawingArea *da, cairo_t *cr, int width, int height, gpointer ud)
{
    (void)da;
    App *a = ud;

    /* background */
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);

    /* weekend shading + day grid + month separators */
    cairo_set_line_width(cr, 1.0);
    for (int d = 0; d <= a->total_days; d++) {
        double gx = d * a->day_width;
        GDate g;
        g_date_set_julian(&g, a->origin_jul + d);
        GDateWeekday wd = g_date_get_weekday(&g);
        if (wd == G_DATE_SATURDAY || wd == G_DATE_SUNDAY) {
            cairo_set_source_rgba(cr, 0.93, 0.94, 0.96, 1.0);
            cairo_rectangle(cr, gx, 0, a->day_width, height);
            cairo_fill(cr);
        }
        if (g_date_get_day(&g) == 1) {
            cairo_set_source_rgb(cr, 0.78, 0.80, 0.83);
            cairo_move_to(cr, gx + 0.5, 0);
            cairo_line_to(cr, gx + 0.5, height);
            cairo_stroke(cr);
        } else if (a->day_width >= 8) {
            cairo_set_source_rgb(cr, 0.93, 0.93, 0.94);
            cairo_move_to(cr, gx + 0.5, 0);
            cairo_line_to(cr, gx + 0.5, height);
            cairo_stroke(cr);
        }
    }

    /* row separators */
    cairo_set_source_rgb(cr, 0.91, 0.91, 0.92);
    for (guint i = 1; i <= a->tasks->len; i++) {
        double y = i * a->row_h + 0.5;
        cairo_move_to(cr, 0, y);
        cairo_line_to(cr, width, y);
    }
    cairo_stroke(cr);

    /* today line */
    guint32 tj = today_jul();
    if (tj >= a->origin_jul && tj <= a->origin_jul + a->total_days) {
        double x = x_for_jul(a, tj);
        cairo_set_source_rgba(cr, 0.85, 0.20, 0.20, 0.85);
        cairo_set_line_width(cr, 2.0);
        cairo_move_to(cr, x + 0.5, 0);
        cairo_line_to(cr, x + 0.5, height);
        cairo_stroke(cr);
    }

    /* dependency arrows (drawn under the bars' selection ring is fine) */
    cairo_set_line_width(cr, 1.5);
    for (guint i = 0; i < a->tasks->len; i++) {
        Task *t = g_ptr_array_index(a->tasks, i);
        for (guint k = 0; k < t->deps->len; k++) {
            int pi = task_index_by_id(a, g_array_index(t->deps, int, k));
            if (pi < 0) continue;
            Task *p = g_ptr_array_index(a->tasks, pi);

            double xp = x_for_jul(a, task_end_jul(p) + 1);
            double yp = pi * a->row_h + a->row_h / 2.0;
            double xs = x_for_jul(a, task_start_jul(t));
            double ys = i * a->row_h + a->row_h / 2.0;

            /* A task should start only after the tasks it depends on finish.
             * If it starts on or before a predecessor's last day, the schedule
             * is violated (it sits in front of its dependency in time) — flag
             * that link in red. */
            gboolean conflict = task_start_jul(t) <= task_end_jul(p);
            if (conflict)
                cairo_set_source_rgba(cr, 0.85, 0.20, 0.20, 0.95);
            else
                cairo_set_source_rgba(cr, 0.45, 0.45, 0.5, 0.9);
            cairo_move_to(cr, xp, yp);
            cairo_line_to(cr, xp + 8, yp);
            cairo_line_to(cr, xp + 8, ys);
            cairo_line_to(cr, xs - 1, ys);
            cairo_stroke(cr);
            /* arrowhead */
            cairo_move_to(cr, xs - 1, ys);
            cairo_line_to(cr, xs - 7, ys - 4);
            cairo_line_to(cr, xs - 7, ys + 4);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
    }

    /* bars */
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);
    for (guint i = 0; i < a->tasks->len; i++) {
        Task *t = g_ptr_array_index(a->tasks, i);
        double x0 = x_for_jul(a, task_start_jul(t));
        double w  = t->duration * a->day_width;
        double y  = i * a->row_h + BAR_PAD;
        double h  = a->row_h - 2 * BAR_PAD;
        GdkRGBA c = t->color;

        rrect(cr, x0, y, w, h, 5);
        cairo_set_source_rgba(cr, c.red, c.green, c.blue, 0.30);
        cairo_fill(cr);

        if (t->progress > 0) {
            cairo_save(cr);
            rrect(cr, x0, y, w, h, 5);
            cairo_clip(cr);
            cairo_set_source_rgba(cr, c.red, c.green, c.blue, 0.95);
            cairo_rectangle(cr, x0, y, w * t->progress / 100.0, h);
            cairo_fill(cr);
            cairo_restore(cr);
        }

        rrect(cr, x0, y, w, h, 5);
        cairo_set_source_rgba(cr, c.red * 0.55, c.green * 0.55, c.blue * 0.55, 1.0);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);

        if (t == a->selected) {
            rrect(cr, x0 - 2, y - 2, w + 4, h + 4, 7);
            cairo_set_source_rgb(cr, 0.13, 0.42, 0.86);
            cairo_set_line_width(cr, 2.0);
            cairo_stroke(cr);
        }

        if (w > 34) {
            char buf[8];
            g_snprintf(buf, sizeof buf, "%d%%", t->progress);
            cairo_text_extents_t ext;
            cairo_text_extents(cr, buf, &ext);
            cairo_set_source_rgb(cr, 0.15, 0.15, 0.15);
            cairo_move_to(cr, x0 + w - ext.width - 6, y + h / 2 + ext.height / 2);
            cairo_show_text(cr, buf);
        }
    }
}

static void draw_ruler(GtkDrawingArea *da, cairo_t *cr, int width, int height, gpointer ud)
{
    (void)da;
    App *a = ud;
    static const char *MON[] = { "", "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

    cairo_set_source_rgb(cr, 0.96, 0.96, 0.97);
    cairo_paint(cr);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12);

    for (int d = 0; d <= a->total_days; d++) {
        double gx = d * a->day_width;
        GDate g;
        g_date_set_julian(&g, a->origin_jul + d);
        if (g_date_get_day(&g) == 1 || d == 0) {
            cairo_set_source_rgb(cr, 0.70, 0.72, 0.75);
            cairo_move_to(cr, gx + 0.5, 0);
            cairo_line_to(cr, gx + 0.5, height);
            cairo_stroke(cr);

            char buf[24];
            g_snprintf(buf, sizeof buf, "%s %d",
                       MON[g_date_get_month(&g)], g_date_get_year(&g));
            cairo_set_source_rgb(cr, 0.20, 0.22, 0.27);
            cairo_move_to(cr, gx + 5, 16);
            cairo_show_text(cr, buf);
        }
    }

    /* day numbers when there is room */
    if (a->day_width >= 18) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 10);
        for (int d = 0; d < a->total_days; d++) {
            double gx = d * a->day_width;
            GDate g;
            g_date_set_julian(&g, a->origin_jul + d);
            char buf[8];
            g_snprintf(buf, sizeof buf, "%d", g_date_get_day(&g));
            cairo_text_extents_t ext;
            cairo_text_extents(cr, buf, &ext);
            GDateWeekday wd = g_date_get_weekday(&g);
            if (wd == G_DATE_SATURDAY || wd == G_DATE_SUNDAY)
                cairo_set_source_rgb(cr, 0.6, 0.4, 0.4);
            else
                cairo_set_source_rgb(cr, 0.45, 0.47, 0.5);
            cairo_move_to(cr, gx + a->day_width / 2 - ext.width / 2, HEADER_H - 8);
            cairo_show_text(cr, buf);
        }
    }

    cairo_set_source_rgb(cr, 0.75, 0.77, 0.80);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, height - 0.5);
    cairo_line_to(cr, width, height - 0.5);
    cairo_stroke(cr);
}

static void draw_names(GtkDrawingArea *da, cairo_t *cr, int width, int height, gpointer ud)
{
    (void)da; (void)height;
    App *a = ud;
    static const char *MON[] = { "", "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

    cairo_set_source_rgb(cr, 0.985, 0.985, 0.99);
    cairo_paint(cr);

    for (guint i = 0; i < a->tasks->len; i++) {
        Task *t = g_ptr_array_index(a->tasks, i);
        double y = i * a->row_h;

        if (t == a->selected) {
            cairo_set_source_rgba(cr, 0.13, 0.42, 0.86, 0.12);
            cairo_rectangle(cr, 0, y, width, a->row_h);
            cairo_fill(cr);
        }
        /* color chip */
        cairo_set_source_rgba(cr, t->color.red, t->color.green, t->color.blue, 1.0);
        rrect(cr, 8, y + a->row_h / 2 - 5, 10, 10, 2);
        cairo_fill(cr);

        cairo_set_source_rgb(cr, 0.13, 0.13, 0.16);
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 12);
        cairo_move_to(cr, 26, y + a->row_h / 2.0 - 2);
        cairo_show_text(cr, t->name);

        char buf[128];
        if (t->assignee && *t->assignee)
            g_snprintf(buf, sizeof buf, "%s %d  ·  %dd  ·  %s",
                       MON[g_date_get_month(&t->start)], g_date_get_day(&t->start),
                       t->duration, t->assignee);
        else
            g_snprintf(buf, sizeof buf, "%s %d  ·  %dd",
                       MON[g_date_get_month(&t->start)], g_date_get_day(&t->start),
                       t->duration);
        cairo_set_source_rgb(cr, 0.5, 0.52, 0.56);
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 10);
        cairo_move_to(cr, 26, y + a->row_h / 2.0 + 11);
        cairo_show_text(cr, buf);

        cairo_set_source_rgb(cr, 0.91, 0.91, 0.92);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, 0, y + a->row_h + 0.5);
        cairo_line_to(cr, width, y + a->row_h + 0.5);
        cairo_stroke(cr);
    }

    cairo_set_source_rgb(cr, 0.80, 0.82, 0.85);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, width - 0.5, 0);
    cairo_line_to(cr, width - 0.5, height);
    cairo_stroke(cr);
}

/* ------------------------------------------------------------------ */
/* export (PDF / SVG / PNG via cairo, reusing the on-screen drawing)  */
/* ------------------------------------------------------------------ */

static void document_size(App *a, double *w, double *h, double *cw, double *ch)
{
    double chart_w = ceil(a->total_days * a->day_width);
    double chart_h = (double)a->tasks->len * a->row_h;
    if (chart_w < 1)      chart_w = 1;
    if (chart_h < a->row_h)  chart_h = a->row_h;
    *cw = chart_w;
    *ch = chart_h;
    *w  = NAMES_W + chart_w;
    *h  = HEADER_H + chart_h;
}

/* Paint the entire chart (names + ruler + bars) into one cairo context. */
static void render_document(App *a, cairo_t *cr)
{
    double total_w, total_h, chart_w, chart_h;
    document_size(a, &total_w, &total_h, &chart_w, &chart_h);

    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_rectangle(cr, 0, 0, total_w, total_h);
    cairo_fill(cr);

    /* chart body, offset by the names column and the ruler */
    cairo_save(cr);
    cairo_translate(cr, NAMES_W, HEADER_H);
    cairo_rectangle(cr, 0, 0, chart_w, chart_h);
    cairo_clip(cr);
    draw_chart(NULL, cr, (int)chart_w, (int)chart_h, a);
    cairo_restore(cr);

    /* ruler across the top */
    cairo_save(cr);
    cairo_translate(cr, NAMES_W, 0);
    cairo_rectangle(cr, 0, 0, chart_w, HEADER_H);
    cairo_clip(cr);
    draw_ruler(NULL, cr, (int)chart_w, HEADER_H, a);
    cairo_restore(cr);

    /* names column down the left */
    cairo_save(cr);
    cairo_translate(cr, 0, HEADER_H);
    cairo_rectangle(cr, 0, 0, NAMES_W, chart_h);
    cairo_clip(cr);
    draw_names(NULL, cr, NAMES_W, (int)chart_h, a);
    cairo_restore(cr);

    /* top-left corner */
    cairo_set_source_rgb(cr, 0.96, 0.96, 0.97);
    cairo_rectangle(cr, 0, 0, NAMES_W, HEADER_H);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.75, 0.77, 0.80);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, HEADER_H - 0.5);
    cairo_line_to(cr, NAMES_W, HEADER_H - 0.5);
    cairo_move_to(cr, NAMES_W - 0.5, 0);
    cairo_line_to(cr, NAMES_W - 0.5, HEADER_H);
    cairo_stroke(cr);
}

typedef enum { EXP_PDF, EXP_SVG, EXP_PNG } ExportFmt;

static gboolean export_chart(App *a, const char *path, ExportFmt fmt)
{
    double w, h, cw, ch;
    document_size(a, &w, &h, &cw, &ch);

    cairo_surface_t *surf = NULL;
    cairo_t *cr = NULL;
    gboolean ok = TRUE;

    if (fmt == EXP_PDF) {
        surf = cairo_pdf_surface_create(path, w, h);
        cr = cairo_create(surf);
        render_document(a, cr);
        cairo_show_page(cr);
    } else if (fmt == EXP_SVG) {
        surf = cairo_svg_surface_create(path, w, h);
        cr = cairo_create(surf);
        render_document(a, cr);
    } else { /* PNG: render at 2x for crispness */
        double scale = 2.0;
        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                          (int)ceil(w * scale), (int)ceil(h * scale));
        cr = cairo_create(surf);
        cairo_scale(cr, scale, scale);
        render_document(a, cr);
        ok = (cairo_surface_write_to_png(surf, path) == CAIRO_STATUS_SUCCESS);
    }

    if (ok) ok = (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    return ok;
}

/* ------------------------------------------------------------------ */
/* the task editor dialog                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    App                  *app;
    Task                 *task;       /* NULL => creating a new task */
    GtkWindow            *dlg;
    GtkWidget            *name_entry;
    GtkWidget            *assignee_entry;
    GtkWidget            *desc_view;
    GtkWidget            *cal;
    GtkWidget            *dur_spin;
    GtkWidget            *prog_spin;
    GtkWidget            *color_btn;
    GPtrArray            *dep_checks;  /* GtkCheckButton* per other task */
} Editor;

static void editor_free(gpointer p)
{
    Editor *e = p;
    g_ptr_array_unref(e->dep_checks);
    g_free(e);
}

/* Remember the editor's current size so the next one opens the same — kept in
 * memory for the session only, not persisted. */
static void remember_editor_size(App *a, GtkWidget *dlg)
{
    int w = gtk_widget_get_width(dlg);
    int h = gtk_widget_get_height(dlg);
    if (w > 0 && h > 0) { a->editor_w = w; a->editor_h = h; }
}

static gboolean on_editor_close(GtkWindow *dlg, gpointer ud)
{
    remember_editor_size(ud, GTK_WIDGET(dlg));
    return FALSE;   /* let the window close normally */
}

static void on_editor_ok(GtkButton *b, gpointer ud)
{
    (void)b;
    Editor *e = ud;
    App *a = e->app;
    Task *t = e->task;
    gboolean creating = (t == NULL);

    remember_editor_size(a, GTK_WIDGET(e->dlg));
    record_undo(a, UNDO_DISCRETE);

    if (creating) {
        t = g_new0(Task, 1);
        t->id = a->next_id++;
        g_ptr_array_add(a->tasks, t);
    } else {
        g_free(t->name);
        g_free(t->assignee);
        g_free(t->description);
    }

    const char *nm = gtk_editable_get_text(GTK_EDITABLE(e->name_entry));
    t->name = g_strdup((nm && *nm) ? nm : "Untitled task");
    t->assignee = g_strdup(gtk_editable_get_text(GTK_EDITABLE(e->assignee_entry)));

    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(e->desc_view));
    GtkTextIter ds, de;
    gtk_text_buffer_get_bounds(buf, &ds, &de);
    t->description = gtk_text_buffer_get_text(buf, &ds, &de, FALSE);

    GDateTime *dt = gtk_calendar_get_date(GTK_CALENDAR(e->cal));
    g_date_set_dmy(&t->start,
                   g_date_time_get_day_of_month(dt),
                   g_date_time_get_month(dt),
                   g_date_time_get_year(dt));
    g_date_time_unref(dt);

    t->duration = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(e->dur_spin));
    t->progress = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(e->prog_spin));

    if (!t->deps) t->deps = g_array_new(FALSE, FALSE, sizeof(int));
    else          g_array_set_size(t->deps, 0);
    for (guint i = 0; i < e->dep_checks->len; i++) {
        GtkWidget *chk = g_ptr_array_index(e->dep_checks, i);
        if (gtk_check_button_get_active(GTK_CHECK_BUTTON(chk)))
            task_add_dep(t, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(chk), "task-id")));
    }

    t->color = *gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(e->color_btn));

    a->selected = t;
    mark_dirty(a);
    refresh_all(a);
    gtk_window_destroy(e->dlg);
}

static void on_editor_cancel(GtkButton *b, gpointer ud)
{
    Editor *e = ud;
    (void)b;
    remember_editor_size(e->app, GTK_WIDGET(e->dlg));
    gtk_window_destroy(e->dlg);
}

static gboolean on_editor_key(GtkEventControllerKey *c, guint keyval, guint code,
                              GdkModifierType state, gpointer ud)
{
    (void)c; (void)code; (void)state;
    if (keyval == GDK_KEY_Escape) { on_editor_cancel(NULL, ud); return TRUE; }
    return FALSE;
}

static GtkWidget *form_row(GtkWidget *grid, int row, const char *label, GtkWidget *field)
{
    GtkWidget *l = gtk_label_new(label);
    gtk_widget_set_halign(l, GTK_ALIGN_END);
    gtk_widget_add_css_class(l, "dim-label");
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_widget_set_hexpand(field, TRUE);
    gtk_grid_attach(GTK_GRID(grid), field, 1, row, 1, 1);
    return field;
}

/* Pick a comfortable editor size relative to the monitor the app is on. */
static void good_dialog_size(App *a, int *w, int *h)
{
    int sw = 1920, sh = 1080;                 /* sensible fallback */
    GdkDisplay *disp = gdk_display_get_default();
    GdkSurface *surf = a->win ? gtk_native_get_surface(GTK_NATIVE(a->win)) : NULL;
    GdkMonitor *mon  = (surf && disp) ? gdk_display_get_monitor_at_surface(disp, surf) : NULL;
    GdkMonitor *owned = NULL;
    if (!mon && disp) {
        GListModel *mons = gdk_display_get_monitors(disp);
        if (mons && g_list_model_get_n_items(mons) > 0)
            mon = owned = g_list_model_get_item(mons, 0);
    }
    if (mon) {
        GdkRectangle geo;
        gdk_monitor_get_geometry(mon, &geo);
        if (geo.width  > 0) sw = geo.width;
        if (geo.height > 0) sh = geo.height;
    }
    if (owned) g_object_unref(owned);
    *w = CLAMP((int)(sw * 0.24), 380, 480);
    *h = CLAMP((int)(sh * 0.74), 620, 940);
}

static void open_editor(App *a, Task *task)
{
    Editor *e = g_new0(Editor, 1);
    e->app = a;
    e->task = task;
    e->dep_checks = g_ptr_array_new();

    GtkWidget *dlg = gtk_window_new();
    e->dlg = GTK_WINDOW(dlg);
    gtk_window_set_title(GTK_WINDOW(dlg), task ? "Edit Task" : "New Task");
    gtk_window_set_transient_for(GTK_WINDOW(dlg), a->win);
    gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
    int dlg_w, dlg_h;
    if (a->editor_w > 0 && a->editor_h > 0) {     /* reuse this session's size */
        dlg_w = a->editor_w;
        dlg_h = a->editor_h;
    } else {
        good_dialog_size(a, &dlg_w, &dlg_h);
    }
    gtk_window_set_default_size(GTK_WINDOW(dlg), dlg_w, dlg_h);
    g_signal_connect(dlg, "close-request", G_CALLBACK(on_editor_close), a);
    g_object_set_data_full(G_OBJECT(dlg), "editor", e, editor_free);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_window_set_child(GTK_WINDOW(dlg), box);

    /* the form scrolls; the action buttons stay pinned at the bottom */
    GtkWidget *form_sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(form_sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(form_sw, TRUE);
    gtk_box_append(GTK_BOX(box), form_sw);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_widget_set_margin_top(grid, 16);
    gtk_widget_set_margin_bottom(grid, 16);
    gtk_widget_set_margin_start(grid, 16);
    gtk_widget_set_margin_end(grid, 16);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(form_sw), grid);

    e->name_entry = form_row(grid, 0, "Name", gtk_entry_new());
    if (task) gtk_editable_set_text(GTK_EDITABLE(e->name_entry), task->name);
    gtk_entry_set_placeholder_text(GTK_ENTRY(e->name_entry), "Task name");

    e->assignee_entry = form_row(grid, 1, "Assignee", gtk_entry_new());
    if (task && task->assignee) gtk_editable_set_text(GTK_EDITABLE(e->assignee_entry), task->assignee);
    gtk_entry_set_placeholder_text(GTK_ENTRY(e->assignee_entry), "Who is responsible");

    e->cal = gtk_calendar_new();
    GDate sd;
    if (task) sd = task->start; else { g_date_clear(&sd, 1); g_date_set_julian(&sd, today_jul()); }
    GDateTime *dt = g_date_time_new_local(g_date_get_year(&sd), g_date_get_month(&sd),
                                          g_date_get_day(&sd), 0, 0, 0);
    gtk_calendar_set_date(GTK_CALENDAR(e->cal), dt);
    g_date_time_unref(dt);
    form_row(grid, 2, "Start", e->cal);

    e->dur_spin = form_row(grid, 3, "Duration (days)",
                           gtk_spin_button_new_with_range(1, 3650, 1));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->dur_spin), task ? task->duration : 5);

    e->prog_spin = form_row(grid, 4, "Progress (%)",
                            gtk_spin_button_new_with_range(0, 100, 5));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->prog_spin), task ? task->progress : 0);

    /* dependencies: a checklist of the other tasks (multi-select) */
    GtkWidget *dep_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_start(dep_box, 4);
    gtk_widget_set_margin_top(dep_box, 4);
    gtk_widget_set_margin_bottom(dep_box, 4);
    gboolean any_other = FALSE;
    for (guint i = 0; i < a->tasks->len; i++) {
        Task *o = g_ptr_array_index(a->tasks, i);
        if (task && o->id == task->id) continue;        /* no self-dependency */
        GtkWidget *chk = gtk_check_button_new_with_label(o->name);
        g_object_set_data(G_OBJECT(chk), "task-id", GINT_TO_POINTER(o->id));
        if (task && task_has_dep(task, o->id))
            gtk_check_button_set_active(GTK_CHECK_BUTTON(chk), TRUE);
        gtk_box_append(GTK_BOX(dep_box), chk);
        g_ptr_array_add(e->dep_checks, chk);
        any_other = TRUE;
    }
    if (!any_other) {
        GtkWidget *none = gtk_label_new("No other tasks yet");
        gtk_widget_add_css_class(none, "dim-label");
        gtk_widget_set_halign(none, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(dep_box), none);
    }
    GtkWidget *dep_sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(dep_sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(dep_sw), dep_box);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(dep_sw), 72);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(dep_sw), 132);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(dep_sw), TRUE);
    gtk_widget_add_css_class(dep_sw, "frame");
    gtk_widget_set_hexpand(dep_sw, TRUE);

    GtkWidget *dep_label = gtk_label_new("Depends on");
    gtk_widget_set_halign(dep_label, GTK_ALIGN_END);
    gtk_widget_set_valign(dep_label, GTK_ALIGN_START);
    gtk_widget_add_css_class(dep_label, "dim-label");
    gtk_grid_attach(GTK_GRID(grid), dep_label, 0, 5, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), dep_sw, 1, 5, 1, 1);

    GdkRGBA col;
    if (task) col = task->color;
    else gdk_rgba_parse(&col, PALETTE[(a->next_id) % PALETTE_N]);
    e->color_btn = gtk_color_dialog_button_new(gtk_color_dialog_new());
    gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(e->color_btn), &col);
    form_row(grid, 6, "Color", e->color_btn);

    /* description: a multi-line text view spanning the row */
    GtkWidget *desc_label = gtk_label_new("Description");
    gtk_widget_set_halign(desc_label, GTK_ALIGN_END);
    gtk_widget_set_valign(desc_label, GTK_ALIGN_START);
    gtk_widget_add_css_class(desc_label, "dim-label");
    gtk_grid_attach(GTK_GRID(grid), desc_label, 0, 7, 1, 1);

    e->desc_view = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(e->desc_view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(e->desc_view), 4);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(e->desc_view), 4);
    if (task && task->description)
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(e->desc_view)),
                                 task->description, -1);
    GtkWidget *desc_sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(desc_sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(desc_sw), e->desc_view);
    gtk_widget_set_size_request(desc_sw, -1, 72);
    gtk_widget_add_css_class(desc_sw, "frame");
    gtk_widget_set_hexpand(desc_sw, TRUE);
    gtk_grid_attach(GTK_GRID(grid), desc_sw, 1, 7, 1, 1);

    /* buttons (pinned below the scrolling form) */
    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    gtk_widget_set_margin_end(btns, 16);
    gtk_widget_set_margin_bottom(btns, 16);
    gtk_widget_set_margin_top(btns, 4);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    GtkWidget *ok = gtk_button_new_with_label(task ? "Save" : "Add");
    gtk_widget_add_css_class(ok, "suggested-action");
    gtk_box_append(GTK_BOX(btns), cancel);
    gtk_box_append(GTK_BOX(btns), ok);
    gtk_box_append(GTK_BOX(box), btns);

    g_signal_connect(cancel, "clicked", G_CALLBACK(on_editor_cancel), e);
    g_signal_connect(ok, "clicked", G_CALLBACK(on_editor_ok), e);
    gtk_window_set_default_widget(GTK_WINDOW(dlg), ok);   /* Enter confirms */

    GtkEventController *kc = gtk_event_controller_key_new();   /* Escape cancels */
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_editor_key), e);
    gtk_widget_add_controller(dlg, kc);

    gtk_window_present(GTK_WINDOW(dlg));
    gtk_widget_grab_focus(e->name_entry);
}

/* ------------------------------------------------------------------ */
/* save / load (GKeyFile, .gantt)                                     */
/* ------------------------------------------------------------------ */

static GKeyFile *doc_to_keyfile(App *a)
{
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_string(kf, "meta", "app", "gtkantt");
    g_key_file_set_integer(kf, "meta", "version", 1);
    g_key_file_set_integer(kf, "meta", "selected", a->selected ? a->selected->id : -1);

    for (guint i = 0; i < a->tasks->len; i++) {
        Task *t = g_ptr_array_index(a->tasks, i);
        char grp[32];
        g_snprintf(grp, sizeof grp, "task %d", t->id);
        char start[16];
        g_snprintf(start, sizeof start, "%04d-%02d-%02d",
                   g_date_get_year(&t->start), g_date_get_month(&t->start),
                   g_date_get_day(&t->start));
        g_key_file_set_integer(kf, grp, "order", (int)i);
        g_key_file_set_string (kf, grp, "name", t->name);
        g_key_file_set_string (kf, grp, "assignee", t->assignee ? t->assignee : "");
        g_key_file_set_string (kf, grp, "description", t->description ? t->description : "");
        g_key_file_set_string (kf, grp, "start", start);
        g_key_file_set_integer(kf, grp, "duration", t->duration);
        g_key_file_set_integer(kf, grp, "progress", t->progress);
        g_key_file_set_integer_list(kf, grp, "deps", (int *)t->deps->data, t->deps->len);
        char *cs = gdk_rgba_to_string(&t->color);
        g_key_file_set_string(kf, grp, "color", cs);
        g_free(cs);
    }
    return kf;
}

static gboolean save_to_path(App *a, const char *path, GError **err)
{
    GKeyFile *kf = doc_to_keyfile(a);
    gboolean ok = g_key_file_save_to_file(kf, path, err);
    g_key_file_free(kf);
    if (ok) {
        g_free(a->filepath);
        a->filepath = g_strdup(path);
        a->dirty = FALSE;
        update_title(a);
    }
    return ok;
}

static void doc_from_keyfile(App *a, GKeyFile *kf)
{
    g_ptr_array_set_size(a->tasks, 0);
    a->selected = NULL;
    a->next_id = 1;

    gsize n;
    char **groups = g_key_file_get_groups(kf, &n);
    for (gsize i = 0; i < n; i++) {
        if (!g_str_has_prefix(groups[i], "task ")) continue;
        Task *t = g_new0(Task, 1);
        t->id = atoi(groups[i] + 5);
        t->name = g_key_file_get_string(kf, groups[i], "name", NULL);
        if (!t->name) t->name = g_strdup("Untitled");
        t->assignee = g_key_file_get_string(kf, groups[i], "assignee", NULL);
        if (!t->assignee) t->assignee = g_strdup("");
        t->description = g_key_file_get_string(kf, groups[i], "description", NULL);
        if (!t->description) t->description = g_strdup("");

        char *s = g_key_file_get_string(kf, groups[i], "start", NULL);
        int y = 2026, m = 1, d = 1;
        if (s) sscanf(s, "%d-%d-%d", &y, &m, &d);
        g_free(s);
        g_date_set_dmy(&t->start, d, m, y);

        t->duration = g_key_file_get_integer(kf, groups[i], "duration", NULL);
        if (t->duration < 1) t->duration = 1;
        t->progress = g_key_file_get_integer(kf, groups[i], "progress", NULL);

        t->deps = g_array_new(FALSE, FALSE, sizeof(int));
        gsize ndep = 0;
        int *dl = g_key_file_get_integer_list(kf, groups[i], "deps", &ndep, NULL);
        if (dl) {
            for (gsize j = 0; j < ndep; j++) task_add_dep(t, dl[j]);
            g_free(dl);
        } else if (g_key_file_has_key(kf, groups[i], "dep", NULL)) {  /* legacy single dep */
            task_add_dep(t, g_key_file_get_integer(kf, groups[i], "dep", NULL));
        }

        char *cs = g_key_file_get_string(kf, groups[i], "color", NULL);
        if (!cs || !gdk_rgba_parse(&t->color, cs))
            gdk_rgba_parse(&t->color, PALETTE[t->id % PALETTE_N]);
        g_free(cs);

        g_ptr_array_add(a->tasks, t);
        if (t->id >= a->next_id) a->next_id = t->id + 1;
    }
    g_strfreev(groups);

    if (g_key_file_has_key(kf, "meta", "selected", NULL)) {
        int sel = g_key_file_get_integer(kf, "meta", "selected", NULL);
        a->selected = (sel >= 0) ? task_get(a, sel) : NULL;
    }
}

static char *doc_serialize(App *a)
{
    GKeyFile *kf = doc_to_keyfile(a);
    char *data = g_key_file_to_data(kf, NULL, NULL);
    g_key_file_free(kf);
    return data;
}

static void doc_load_data(App *a, const char *data)
{
    GKeyFile *kf = g_key_file_new();
    if (g_key_file_load_from_data(kf, data, (gsize)-1, G_KEY_FILE_NONE, NULL))
        doc_from_keyfile(a, kf);
    g_key_file_free(kf);
}

/* ------------------------------------------------------------------ */
/* undo / redo (stacks of serialized document snapshots)              */
/* ------------------------------------------------------------------ */

static void undo_set_sensitivity(App *a)
{
    if (a->undo_btn) gtk_widget_set_sensitive(a->undo_btn, a->undo_stack->len > 0);
    if (a->redo_btn) gtk_widget_set_sensitive(a->redo_btn, a->redo_stack->len > 0);
}

static void undo_clear(App *a)
{
    if (a->undo_stack) g_ptr_array_set_size(a->undo_stack, 0);
    if (a->redo_stack) g_ptr_array_set_size(a->redo_stack, 0);
    a->last_op = -1;
    undo_set_sensitivity(a);
}

/* Push a snapshot (takes ownership) and drop the redo history. */
static void undo_push(App *a, char *snap)
{
    g_ptr_array_add(a->undo_stack, snap);
    g_ptr_array_set_size(a->redo_stack, 0);
    while (a->undo_stack->len > 200) g_ptr_array_remove_index(a->undo_stack, 0);
    undo_set_sensitivity(a);
}

/* Record the current state before a mutation. Consecutive same-kind edits
 * within a short window coalesce into one step (e.g. holding an arrow key). */
static void record_undo(App *a, int op)
{
    gint64 now = g_get_monotonic_time();
    if (op > 0 && op == a->last_op && now - a->last_op_time < 700000) {
        a->last_op_time = now;
        return;
    }
    undo_push(a, doc_serialize(a));
    a->last_op = op;
    a->last_op_time = now;
}

static void act_undo(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    if (a->undo_stack->len == 0) return;
    g_ptr_array_add(a->redo_stack, doc_serialize(a));
    char *prev = g_ptr_array_steal_index(a->undo_stack, a->undo_stack->len - 1);
    doc_load_data(a, prev);
    g_free(prev);
    a->last_op = -1;
    a->dirty = TRUE;
    refresh_all(a);
    undo_set_sensitivity(a);
}

static void act_redo(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    if (a->redo_stack->len == 0) return;
    g_ptr_array_add(a->undo_stack, doc_serialize(a));
    char *next = g_ptr_array_steal_index(a->redo_stack, a->redo_stack->len - 1);
    doc_load_data(a, next);
    g_free(next);
    a->last_op = -1;
    a->dirty = TRUE;
    refresh_all(a);
    undo_set_sensitivity(a);
}

static gboolean load_from_path(App *a, const char *path, GError **err)
{
    GKeyFile *kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, err)) {
        g_key_file_free(kf);
        return FALSE;
    }
    doc_from_keyfile(a, kf);
    g_key_file_free(kf);

    g_free(a->filepath);
    a->filepath = g_strdup(path);
    a->dirty = FALSE;
    undo_clear(a);
    refresh_all(a);
    return TRUE;
}

static void on_open_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);
    GError *err = NULL;
    if (!load_from_path(a, path, &err)) {
        g_warning("open failed: %s", err ? err->message : "?");
        g_clear_error(&err);
    }
    g_free(path);
    g_object_unref(f);
}

static void on_save_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);
    GError *err = NULL;
    if (!save_to_path(a, path, &err)) {
        g_warning("save failed: %s", err ? err->message : "?");
        g_clear_error(&err);
    }
    g_free(path);
    g_object_unref(f);
}

static GtkFileDialog *make_file_dialog(void)
{
    GtkFileDialog *fd = gtk_file_dialog_new();
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "Gantt files (*.gantt)");
    gtk_file_filter_add_pattern(flt, "*.gantt");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(fd, G_LIST_MODEL(filters));
    g_object_unref(filters);
    g_object_unref(flt);
    return fd;
}

/* ------------------------------------------------------------------ */
/* toolbar actions                                                    */
/* ------------------------------------------------------------------ */

static void act_add   (GtkButton *b, gpointer ud) { (void)b; open_editor(ud, NULL); }

static void act_edit(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    if (a->selected) open_editor(a, a->selected);
}

static void act_delete(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    if (!a->selected) return;
    record_undo(a, UNDO_DISCRETE);
    int id = a->selected->id;
    /* clear dangling dependencies */
    for (guint i = 0; i < a->tasks->len; i++)
        task_remove_dep(g_ptr_array_index(a->tasks, i), id);
    g_ptr_array_remove(a->tasks, a->selected);
    a->selected = NULL;
    mark_dirty(a);
    refresh_all(a);
}

static void do_new(App *a)
{
    g_ptr_array_set_size(a->tasks, 0);
    a->selected = NULL;
    a->next_id = 1;
    g_clear_pointer(&a->filepath, g_free);
    a->dirty = FALSE;
    undo_clear(a);
    refresh_all(a);
}

static void do_open(App *a)
{
    GtkFileDialog *fd = make_file_dialog();
    gtk_file_dialog_open(fd, a->win, NULL, on_open_done, a);
    g_object_unref(fd);
}

static void do_quit(App *a)
{
    a->quitting = TRUE;
    gtk_window_destroy(a->win);
}

/* Ask before discarding unsaved work, then run `proceed`. */
typedef struct { App *a; void (*proceed)(App *); } Confirm;

static void on_confirm_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    Confirm *c = ud;
    int btn = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src), res, NULL);
    if (btn == 1) c->proceed(c->a);   /* 1 = Discard */
    g_free(c);
}

static void confirm_discard(App *a, void (*proceed)(App *))
{
    if (!a->dirty) { proceed(a); return; }
    GtkAlertDialog *d = gtk_alert_dialog_new("Discard unsaved changes?");
    gtk_alert_dialog_set_detail(d, "The current chart has unsaved changes that will be lost.");
    const char *btns[] = { "Cancel", "Discard", NULL };
    gtk_alert_dialog_set_buttons(d, btns);
    gtk_alert_dialog_set_cancel_button(d, 0);
    gtk_alert_dialog_set_default_button(d, 0);
    Confirm *c = g_new(Confirm, 1);
    c->a = a;
    c->proceed = proceed;
    gtk_alert_dialog_choose(d, a->win, NULL, on_confirm_done, c);
    g_object_unref(d);
}

static void act_new (GtkButton *b, gpointer ud) { (void)b; confirm_discard(ud, do_new);  }
static void act_open(GtkButton *b, gpointer ud) { (void)b; confirm_discard(ud, do_open); }

static gboolean on_close_request(GtkWindow *win, gpointer ud)
{
    (void)win;
    App *a = ud;
    if (a->quitting || !a->dirty) return FALSE;   /* allow the window to close */
    confirm_discard(a, do_quit);
    return TRUE;                                   /* block; do_quit closes if confirmed */
}

static void act_save(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    if (a->filepath) {
        GError *err = NULL;
        if (!save_to_path(a, a->filepath, &err)) {
            g_warning("save failed: %s", err ? err->message : "?");
            g_clear_error(&err);
        }
        return;
    }
    GtkFileDialog *fd = make_file_dialog();
    gtk_file_dialog_set_initial_name(fd, "chart.gantt");
    gtk_file_dialog_save(fd, a->win, NULL, on_save_done, a);
    g_object_unref(fd);
}

static void act_save_as(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    GtkFileDialog *fd = make_file_dialog();
    gtk_file_dialog_set_initial_name(fd, a->filepath ? NULL : "chart.gantt");
    gtk_file_dialog_save(fd, a->win, NULL, on_save_done, a);
    g_object_unref(fd);
}

static void on_export_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);

    /* pick the format from the extension, defaulting to PDF */
    ExportFmt fmt = EXP_PDF;
    char *lower = g_ascii_strdown(path, -1);
    char *final = path;
    if (g_str_has_suffix(lower, ".svg"))      fmt = EXP_SVG;
    else if (g_str_has_suffix(lower, ".png"))  fmt = EXP_PNG;
    else if (g_str_has_suffix(lower, ".pdf"))  fmt = EXP_PDF;
    else { final = g_strconcat(path, ".pdf", NULL); fmt = EXP_PDF; }

    if (!export_chart(a, final, fmt))
        g_warning("export failed: %s", final);
    if (final != path) g_free(final);
    g_free(lower);
    g_free(path);
    g_object_unref(f);
}

static void act_export(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    GtkFileDialog *fd = gtk_file_dialog_new();
    gtk_file_dialog_set_title(fd, "Export chart");

    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    const char *names[]    = { "PDF document (*.pdf)", "SVG image (*.svg)", "PNG image (*.png)" };
    const char *patterns[] = { "*.pdf", "*.svg", "*.png" };
    for (int i = 0; i < 3; i++) {
        GtkFileFilter *flt = gtk_file_filter_new();
        gtk_file_filter_set_name(flt, names[i]);
        gtk_file_filter_add_pattern(flt, patterns[i]);
        g_list_store_append(filters, flt);
        g_object_unref(flt);
    }
    gtk_file_dialog_set_filters(fd, G_LIST_MODEL(filters));
    g_object_unref(filters);

    gtk_file_dialog_set_initial_name(fd, "chart.pdf");
    gtk_file_dialog_save(fd, a->win, NULL, on_export_done, a);
    g_object_unref(fd);
}

static void scroll_to_jul(App *a, guint32 jul)
{
    GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment(a->chart_sw);
    double x = x_for_jul(a, jul);
    double page = gtk_adjustment_get_page_size(adj);
    double v = x - page / 2;
    double lo = gtk_adjustment_get_lower(adj);
    double hi = gtk_adjustment_get_upper(adj) - page;
    gtk_adjustment_set_value(adj, CLAMP(v, lo, MAX(lo, hi)));
}

static void act_today(GtkButton *b, gpointer ud) { (void)b; scroll_to_jul(ud, today_jul()); }

static void set_zoom(App *a, double dw)
{
    /* keep the date under the viewport centre roughly stable */
    GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment(a->chart_sw);
    double page = gtk_adjustment_get_page_size(adj);
    double centre_x = gtk_adjustment_get_value(adj) + page / 2;
    double centre_day = (a->day_width > 0) ? centre_x / a->day_width : 0;

    a->day_width = CLAMP(dw, MIN_DAY_W, MAX_DAY_W);
    refresh_all(a);

    double nv = centre_day * a->day_width - page / 2;
    double hi = gtk_adjustment_get_upper(adj) - page;
    gtk_adjustment_set_value(adj, CLAMP(nv, 0, MAX(0, hi)));
}

static void act_zoom_in (GtkButton *b, gpointer ud) { (void)b; App *a = ud; set_zoom(a, a->day_width * 1.3); }
static void act_zoom_out(GtkButton *b, gpointer ud) { (void)b; App *a = ud; set_zoom(a, a->day_width / 1.3); }

/* ------------------------------------------------------------------ */
/* keyboard-shortcut help dialog                                      */
/* ------------------------------------------------------------------ */

static void help_section(GtkGrid *g, int *row, const char *title)
{
    GtkWidget *h = gtk_label_new(NULL);
    char *m = g_markup_printf_escaped("<b>%s</b>", title);
    gtk_label_set_markup(GTK_LABEL(h), m);
    g_free(m);
    gtk_widget_set_halign(h, GTK_ALIGN_START);
    gtk_widget_set_margin_top(h, *row ? 14 : 0);
    gtk_grid_attach(g, h, 0, (*row)++, 2, 1);
}

static void help_row(GtkGrid *g, int *row, const char *keys, const char *desc)
{
    GtkWidget *k = gtk_label_new(NULL);
    char *m = g_markup_printf_escaped("<tt>%s</tt>", keys);
    gtk_label_set_markup(GTK_LABEL(k), m);
    g_free(m);
    gtk_widget_set_halign(k, GTK_ALIGN_END);
    gtk_widget_set_valign(k, GTK_ALIGN_START);
    GtkWidget *d = gtk_label_new(desc);
    gtk_widget_set_halign(d, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(d), 0.0);
    gtk_grid_attach(g, k, 0, *row, 1, 1);
    gtk_grid_attach(g, d, 1, (*row)++, 1, 1);
}

static void act_help(GtkButton *b, gpointer ud)
{
    (void)b;
    App *a = ud;
    GtkWidget *dlg = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(dlg), "Keyboard Shortcuts");
    gtk_window_set_transient_for(GTK_WINDOW(dlg), a->win);
    gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 480, 560);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(GTK_WINDOW(dlg), box);

    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(sw, TRUE);
    gtk_box_append(GTK_BOX(box), sw);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 20);
    gtk_widget_set_margin_top(grid, 18);
    gtk_widget_set_margin_bottom(grid, 18);
    gtk_widget_set_margin_start(grid, 18);
    gtk_widget_set_margin_end(grid, 18);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), grid);

    int row = 0;
    GtkGrid *G = GTK_GRID(grid);
    help_section(G, &row, "Tasks");
    help_row(G, &row, "\xE2\x86\x91 / \xE2\x86\x93",            "Select previous / next task");
    help_row(G, &row, "Ctrl+\xE2\x86\x91 / Ctrl+\xE2\x86\x93",  "Move task up / down");
    help_row(G, &row, "Insert",                                "Add task");
    help_row(G, &row, "Delete",                                "Delete selected task");
    help_row(G, &row, "Enter / Space",                         "Edit selected task");
    help_row(G, &row, "double-click",                          "Edit task (bar or sidebar)");

    help_section(G, &row, "Edit selected task");
    help_row(G, &row, "\xE2\x86\x90 / \xE2\x86\x92",                       "Move earlier / later (1 day)");
    help_row(G, &row, "Shift+\xE2\x86\x90 / Shift+\xE2\x86\x92",           "Shorten / lengthen (1 day)");
    help_row(G, &row, "PgUp / PgDn",                                       "Progress +/- 5%");

    help_section(G, &row, "Dependencies");
    help_row(G, &row, "Ctrl+click",        "Link clicked task to the selected one");
    help_row(G, &row, "Ctrl+Shift+click",  "Unlink clicked task from the selected");

    help_section(G, &row, "View");
    help_row(G, &row, "+ / -",            "Zoom in / out");
    help_row(G, &row, "Ctrl+scroll",      "Zoom in / out");
    help_row(G, &row, "Ctrl+Shift+scroll", "Row height");

    help_section(G, &row, "File & edit");
    help_row(G, &row, "Ctrl+N",                "New chart");
    help_row(G, &row, "Ctrl+O",                "Open");
    help_row(G, &row, "Ctrl+S",                "Save");
    help_row(G, &row, "Ctrl+E",                "Export\xE2\x80\xA6");
    help_row(G, &row, "Ctrl+Z",                "Undo");
    help_row(G, &row, "Ctrl+Y / Ctrl+Shift+Z", "Redo");

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    gtk_widget_set_margin_end(btns, 14);
    gtk_widget_set_margin_bottom(btns, 14);
    gtk_widget_set_margin_top(btns, 6);
    GtkWidget *close = gtk_button_new_with_label("Close");
    g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_destroy), dlg);
    gtk_box_append(GTK_BOX(btns), close);
    gtk_box_append(GTK_BOX(box), btns);
    gtk_window_set_default_widget(GTK_WINDOW(dlg), close);

    gtk_window_present(GTK_WINDOW(dlg));
}

/* ------------------------------------------------------------------ */
/* chart interaction                                                  */
/* ------------------------------------------------------------------ */

/* returns task at (x,y) and, via *mode, whether the cursor is on an edge */
static Task *hit_test(App *a, double x, double y, int *mode)
{
    int row = (int)(y / a->row_h);
    if (row < 0 || row >= (int)a->tasks->len) { *mode = 0; return NULL; }
    Task *t = g_ptr_array_index(a->tasks, row);
    double x0 = x_for_jul(a, task_start_jul(t));
    double x1 = x0 + t->duration * a->day_width;
    if (x < x0 - 2 || x > x1 + 2) { *mode = 0; return NULL; }
    if (fabs(x - x0) <= EDGE_GRAB)      *mode = 2;   /* resize left  */
    else if (fabs(x - x1) <= EDGE_GRAB) *mode = 3;   /* resize right */
    else                                *mode = 1;   /* move         */
    return t;
}

static gboolean on_query_tooltip(GtkWidget *w, int x, int y, gboolean kbd,
                                 GtkTooltip *tip, gpointer ud)
{
    (void)w; (void)kbd;
    App *a = ud;
    int mode;
    Task *t = hit_test(a, x, y, &mode);
    if (!t) return FALSE;

    GDate end = t->start;
    g_date_add_days(&end, t->duration - 1);
    char sbuf[32], ebuf[32];
    fmt_date(&t->start, sbuf, sizeof sbuf);
    fmt_date(&end, ebuf, sizeof ebuf);

    GString *s = g_string_new(NULL);
    char *nm = g_markup_escape_text(t->name, -1);
    g_string_append_printf(s, "<b>%s</b>", nm);
    g_free(nm);
    if (t->assignee && *t->assignee) {
        char *as = g_markup_escape_text(t->assignee, -1);
        g_string_append_printf(s, "\n<i>%s</i>", as);
        g_free(as);
    }
    g_string_append_printf(s, "\n%s \xE2\x86\x92 %s  (%dd, %d%%)",
                           sbuf, ebuf, t->duration, t->progress);
    if (t->description && *t->description) {
        char *de = g_markup_escape_text(t->description, -1);
        g_string_append_printf(s, "\n\n%s", de);
        g_free(de);
    }
    GString *cf = g_string_new(NULL);
    int nc = task_conflicts(a, t, cf);
    if (nc) {
        g_string_append_printf(s,
            "\n\n<span foreground='#ff6b6b'>\xE2\x9A\xA0 starts before %s finish%s</span>",
            cf->str, nc > 1 ? "" : "es");
    }
    g_string_free(cf, TRUE);
    gtk_tooltip_set_markup(tip, s->str);
    g_string_free(s, TRUE);
    return TRUE;
}

static void ensure_row_visible(App *a, int row)
{
    GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(a->chart_sw);
    double y = row * a->row_h;
    double page = gtk_adjustment_get_page_size(v);
    double val = gtk_adjustment_get_value(v);
    if (y < val)                 gtk_adjustment_set_value(v, y);
    else if (y + a->row_h > val + page) gtk_adjustment_set_value(v, y + a->row_h - page);
}

/* Move the selection up/down the task list (delta = -1 or +1). */
static void select_relative(App *a, int delta)
{
    int n = (int)a->tasks->len;
    if (n == 0) return;
    int idx = a->selected ? task_index_by_id(a, a->selected->id) : -1;
    if (idx < 0) idx = (delta > 0) ? -1 : n;        /* none yet -> first / last */
    idx = CLAMP(idx + delta, 0, n - 1);
    a->selected = g_ptr_array_index(a->tasks, idx);
    update_sensitivity(a);
    ensure_row_visible(a, idx);
    gtk_widget_queue_draw(a->chart_area);
    gtk_widget_queue_draw(a->names_area);
    update_details(a);
}

/* Move the selected task up/down in the row order (delta = -1 or +1). */
static void move_selected(App *a, int delta)
{
    if (!a->selected) return;
    int i = task_index_by_id(a, a->selected->id);
    int j = i + delta;
    if (i < 0 || j < 0 || j >= (int)a->tasks->len) return;
    record_undo(a, UNDO_DISCRETE);
    gpointer tmp = a->tasks->pdata[i];
    a->tasks->pdata[i] = a->tasks->pdata[j];
    a->tasks->pdata[j] = tmp;
    mark_dirty(a);
    refresh_all(a);
    ensure_row_visible(a, j);
}

static void act_move_up  (GtkButton *b, gpointer ud) { (void)b; move_selected(ud, -1); }
static void act_move_down(GtkButton *b, gpointer ud) { (void)b; move_selected(ud, +1); }

/* Shift the selected task's start by whole days (keeps duration). */
static void nudge_start(App *a, int days)
{
    Task *t = a->selected;
    if (!t) return;
    long j = (long)task_start_jul(t) + days;
    if (j < 1) return;
    record_undo(a, UNDO_NUDGE);
    g_date_set_julian(&t->start, (guint32)j);
    mark_dirty(a);
    refresh_all(a);
}

/* Grow/shrink the selected task's duration (keeps start). */
static void adjust_duration(App *a, int days)
{
    Task *t = a->selected;
    if (!t) return;
    int nd = MAX(1, t->duration + days);
    if (nd == t->duration) return;
    record_undo(a, UNDO_RESIZE);
    t->duration = nd;
    mark_dirty(a);
    refresh_all(a);
}

/* Bump the selected task's progress, clamped to 0..100. */
static void adjust_progress(App *a, int delta)
{
    Task *t = a->selected;
    if (!t) return;
    int np = CLAMP(t->progress + delta, 0, 100);
    if (np == t->progress) return;
    record_undo(a, UNDO_PROGRESS);
    t->progress = np;
    mark_dirty(a);
    refresh_all(a);
}

/* Click in the name sidebar: select that row's task; double-click edits it. */
static void on_names_pressed(GtkGestureClick *g, int n_press, double x, double y, gpointer ud)
{
    (void)g; (void)x;
    App *a = ud;
    gtk_widget_grab_focus(a->chart_area);
    int row = (int)(y / a->row_h);
    if (row < 0 || row >= (int)a->tasks->len) return;
    Task *t = g_ptr_array_index(a->tasks, row);
    a->selected = t;
    update_sensitivity(a);
    gtk_widget_queue_draw(a->chart_area);
    gtk_widget_queue_draw(a->names_area);
    update_details(a);
    if (n_press == 2) open_editor(a, t);
}

/* Ctrl+scroll zooms the timeline; plain scroll falls through to panning. */
static gboolean on_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer ud)
{
    (void)dx;
    App *a = ud;
    GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
    GdkModifierType st = ev ? gdk_event_get_modifier_state(ev) : 0;
    if (!(st & GDK_CONTROL_MASK) || dy == 0) return FALSE;
    if (st & GDK_SHIFT_MASK) {                 /* Ctrl+Shift+scroll: row height */
        int nh = CLAMP(a->row_h + (dy < 0 ? 4 : -4), ROW_H_MIN, ROW_H_MAX);
        if (nh != a->row_h) { a->row_h = nh; refresh_all(a); }
    } else {                                   /* Ctrl+scroll: time zoom */
        set_zoom(a, dy < 0 ? a->day_width * 1.3 : a->day_width / 1.3);
    }
    return TRUE;
}

static void on_pressed(GtkGestureClick *g, int n_press, double x, double y, gpointer ud)
{
    App *a = ud;
    gtk_widget_grab_focus(a->chart_area);
    GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(g));
    GdkModifierType state = ev ? gdk_event_get_modifier_state(ev)
                               : gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    gboolean ctrl  = (state & GDK_CONTROL_MASK) != 0;
    gboolean shift = (state & GDK_SHIFT_MASK) != 0;

    int mode;
    Task *t = hit_test(a, x, y, &mode);
    if (!t) {
        int row = (int)(y / a->row_h);
        t = (row >= 0 && row < (int)a->tasks->len) ? g_ptr_array_index(a->tasks, row) : NULL;
    }

    /* Ctrl+click links the selected (predecessor) to the clicked task;
     * Ctrl+Shift+click unlinks them. Selection follows the clicked task so
     * a chain A -> B -> C can be built with successive Ctrl+clicks. */
    if (ctrl && a->selected && t && t != a->selected) {
        Task *pred = a->selected;
        if (shift) {
            if (task_has_dep(t, pred->id) || task_has_dep(pred, t->id)) {
                record_undo(a, UNDO_DISCRETE);
                task_remove_dep(t, pred->id);
                task_remove_dep(pred, t->id);
                mark_dirty(a);
            }
        } else if (!task_has_dep(t, pred->id) && !dep_reaches(a, pred->id, t->id)) {
            record_undo(a, UNDO_DISCRETE);
            task_add_dep(t, pred->id);
            mark_dirty(a);
        }
        a->selected = t;
        refresh_all(a);
        return;
    }

    a->selected = t;
    update_sensitivity(a);
    gtk_widget_queue_draw(a->chart_area);
    gtk_widget_queue_draw(a->names_area);
    update_details(a);
    if (n_press == 2 && t) open_editor(a, t);
}

static void on_drag_begin(GtkGestureDrag *g, double sx, double sy, gpointer ud)
{
    App *a = ud;
    g_clear_pointer(&a->drag_snapshot, g_free);
    /* Ctrl(+Shift)+click is reserved for (un)linking dependencies — don't drag
     * and don't disturb the selected predecessor; on_pressed handles it. */
    GdkEvent *ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(g));
    GdkModifierType st = ev ? gdk_event_get_modifier_state(ev) : 0;
    if (st & GDK_CONTROL_MASK) { a->drag_task = NULL; a->drag_mode = 0; return; }

    int mode;
    Task *t = hit_test(a, sx, sy, &mode);
    a->drag_task = t;
    a->drag_mode = t ? mode : 0;
    if (t) {
        a->drag_orig_start = task_start_jul(t);
        a->drag_orig_dur   = t->duration;
        a->selected = t;
        a->drag_snapshot = doc_serialize(a);   /* committed on drag-end if changed */
        update_sensitivity(a);
        update_details(a);
    }
}

static void on_drag_update(GtkGestureDrag *g, double ox, double oy, gpointer ud)
{
    (void)g; (void)oy;
    App *a = ud;
    Task *t = a->drag_task;
    if (!t || a->drag_mode == 0) return;

    int delta = (int)lround(ox / a->day_width);
    if (a->drag_mode == 1) {                       /* move */
        g_date_set_julian(&t->start, MAX(1u, a->drag_orig_start + delta));
    } else if (a->drag_mode == 2) {                /* resize left edge */
        int newdur = a->drag_orig_dur - delta;
        if (newdur < 1) { delta = a->drag_orig_dur - 1; newdur = 1; }
        g_date_set_julian(&t->start, MAX(1u, a->drag_orig_start + delta));
        t->duration = newdur;
    } else {                                       /* resize right edge */
        t->duration = MAX(1, a->drag_orig_dur + delta);
    }
    gtk_widget_queue_draw(a->chart_area);
    gtk_widget_queue_draw(a->names_area);
    update_details(a);
}

static void on_drag_end(GtkGestureDrag *g, double ox, double oy, gpointer ud)
{
    (void)g; (void)ox; (void)oy;
    App *a = ud;
    Task *t = a->drag_task;
    if (t && a->drag_mode) {
        gboolean changed = (task_start_jul(t) != a->drag_orig_start) ||
                           (t->duration != a->drag_orig_dur);
        if (changed && a->drag_snapshot) {
            undo_push(a, a->drag_snapshot);   /* takes ownership */
            a->drag_snapshot = NULL;
            a->last_op = UNDO_DISCRETE;
            a->last_op_time = g_get_monotonic_time();
            mark_dirty(a);
            refresh_all(a);
        }
    }
    g_clear_pointer(&a->drag_snapshot, g_free);
    a->drag_task = NULL;
    a->drag_mode = 0;
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint code,
                       GdkModifierType state, gpointer ud)
{
    (void)c; (void)code;
    App *a = ud;
    gboolean ctrl  = (state & GDK_CONTROL_MASK) != 0;
    gboolean shift = (state & GDK_SHIFT_MASK) != 0;
    if (ctrl && (keyval == GDK_KEY_s || keyval == GDK_KEY_S)) { act_save(NULL, a); return TRUE; }
    if (ctrl && (keyval == GDK_KEY_o || keyval == GDK_KEY_O)) { act_open(NULL, a); return TRUE; }
    if (ctrl && (keyval == GDK_KEY_n || keyval == GDK_KEY_N)) { act_new(NULL, a);  return TRUE; }
    if (ctrl && (keyval == GDK_KEY_e || keyval == GDK_KEY_E)) { act_export(NULL, a); return TRUE; }
    if (ctrl && (keyval == GDK_KEY_z || keyval == GDK_KEY_Z)) { shift ? act_redo(NULL, a) : act_undo(NULL, a); return TRUE; }
    if (ctrl && (keyval == GDK_KEY_y || keyval == GDK_KEY_Y)) { act_redo(NULL, a); return TRUE; }
    if (keyval == GDK_KEY_F1) { act_help(NULL, a); return TRUE; }
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter || keyval == GDK_KEY_space) {
        /* If the user has tabbed to a button, let it activate normally. */
        if (GTK_IS_BUTTON(gtk_window_get_focus(a->win))) return FALSE;
        if (a->selected) open_editor(a, a->selected);
        return TRUE;
    }
    if (keyval == GDK_KEY_Delete || keyval == GDK_KEY_BackSpace) { act_delete(NULL, a); return TRUE; }
    if (keyval == GDK_KEY_Insert) { act_add(NULL, a); return TRUE; }
    if (keyval == GDK_KEY_Up   || keyval == GDK_KEY_KP_Up)   { ctrl ? move_selected(a, -1) : select_relative(a, -1); return TRUE; }
    if (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down) { ctrl ? move_selected(a, +1) : select_relative(a, +1); return TRUE; }

    /* Zoom the timeline (independent of any selection). */
    if (keyval == GDK_KEY_plus  || keyval == GDK_KEY_equal      || keyval == GDK_KEY_KP_Add)      { act_zoom_in(NULL, a);  return TRUE; }
    if (keyval == GDK_KEY_minus || keyval == GDK_KEY_underscore || keyval == GDK_KEY_KP_Subtract) { act_zoom_out(NULL, a); return TRUE; }

    /* Editing the selected task: arrows move/resize in time, PageUp/Down progress. */
    if (a->selected) {
        if (keyval == GDK_KEY_Left  || keyval == GDK_KEY_KP_Left)  { shift ? adjust_duration(a, -1) : nudge_start(a, -1); return TRUE; }
        if (keyval == GDK_KEY_Right || keyval == GDK_KEY_KP_Right) { shift ? adjust_duration(a, +1) : nudge_start(a, +1); return TRUE; }
        if (keyval == GDK_KEY_Page_Up   || keyval == GDK_KEY_KP_Page_Up)   { adjust_progress(a,  5); return TRUE; }
        if (keyval == GDK_KEY_Page_Down || keyval == GDK_KEY_KP_Page_Down) { adjust_progress(a, -5); return TRUE; }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* sample data + window construction                                  */
/* ------------------------------------------------------------------ */

static Task *make_task(App *a, const char *name, const char *assignee,
                       const char *desc, int y, int m, int d,
                       int dur, int prog, int dep, int pal)
{
    Task *t = g_new0(Task, 1);
    t->id = a->next_id++;
    t->name = g_strdup(name);
    t->assignee = g_strdup(assignee ? assignee : "");
    t->description = g_strdup(desc ? desc : "");
    g_date_set_dmy(&t->start, d, m, y);
    t->duration = dur;
    t->progress = prog;
    t->deps = g_array_new(FALSE, FALSE, sizeof(int));
    task_add_dep(t, dep);
    gdk_rgba_parse(&t->color, PALETTE[pal % PALETTE_N]);
    g_ptr_array_add(a->tasks, t);
    return t;
}

static void load_sample(App *a)
{
    int y = 2026, m = 6;
    Task *t1 = make_task(a, "Requirements", "Alice",
        "Gather and sign off on functional requirements with stakeholders.",
        y, m, 22, 6, 100, -1, 0);
    Task *t2 = make_task(a, "Design", "Bob",
        "Architecture and UI mockups; review with the team before build.",
        y, m, 29, 8, 60, t1->id, 1);
    Task *t3 = make_task(a, "Implementation", "Carol",
        "Build the core features against the approved design.",
        y, 7, 8, 18, 25, t2->id, 2);
    Task *t4 = make_task(a, "Testing", "Dave",
        "Integration and acceptance testing; file and triage bugs.",
        y, 7, 27, 10, 0, t3->id, 3);
    Task *t5 = make_task(a, "Documentation", "Alice",
        "User guide and API reference.",
        y, 7, 13, 12, 10, t2->id, 4);
    /* Release waits on both Testing and Documentation */
    Task *rel = make_task(a, "Release", "Bob",
        "Tag, package and publish the 1.0 release.",
        y, 8, 8, 3, 0, t4->id, 5);
    task_add_dep(rel, t5->id);
}

static GtkWidget *tool_button(const char *icon, const char *tip,
                              GCallback cb, App *a)
{
    GtkWidget *b = gtk_button_new_from_icon_name(icon);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_widget_set_focus_on_click(b, FALSE);   /* clicking a tool keeps focus on the canvas */
    g_signal_connect(b, "clicked", cb, a);
    return b;
}

static GtkWidget *new_pane(GtkWidget *area, GtkPolicyType h, GtkPolicyType v)
{
    GtkWidget *sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), h, v);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), area);
    return sw;
}

static void activate(GtkApplication *gapp, gpointer ud)
{
    App *a = ud;

    /* Make the app icon resolvable. When run from the build tree we add the
     * bundled assets dir to the icon search path; once installed the icon lives
     * in the standard hicolor theme and is found without this. */
#ifdef GTKANTT_ICON_PATH
    gtk_icon_theme_add_search_path(
        gtk_icon_theme_get_for_display(gdk_display_get_default()),
        GTKANTT_ICON_PATH);
#endif
    gtk_window_set_default_icon_name("net.cozzyd.Gtkantt");

    GtkWidget *win = gtk_application_window_new(gapp);
    a->win = GTK_WINDOW(win);
    gtk_window_set_icon_name(GTK_WINDOW(win), "net.cozzyd.Gtkantt");
    gtk_window_set_default_size(GTK_WINDOW(win), 1040, 600);

    /* header bar / toolbar */
    GtkWidget *hb = gtk_header_bar_new();
    gtk_window_set_titlebar(GTK_WINDOW(win), hb);

    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb),
        tool_button("appointment-new-symbolic", "Add task (Insert)", G_CALLBACK(act_add), a));
    a->edit_btn = tool_button("document-edit-symbolic", "Edit task", G_CALLBACK(act_edit), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->edit_btn);
    a->del_btn = tool_button("edit-delete-symbolic", "Delete task (Del)", G_CALLBACK(act_delete), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->del_btn);
    a->up_btn = tool_button("go-up-symbolic", "Move task up (Ctrl+Up)", G_CALLBACK(act_move_up), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->up_btn);
    a->down_btn = tool_button("go-down-symbolic", "Move task down (Ctrl+Down)", G_CALLBACK(act_move_down), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->down_btn);
    a->undo_btn = tool_button("edit-undo-symbolic", "Undo (Ctrl+Z)", G_CALLBACK(act_undo), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->undo_btn);
    a->redo_btn = tool_button("edit-redo-symbolic", "Redo (Ctrl+Y)", G_CALLBACK(act_redo), a);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), a->redo_btn);
    undo_set_sensitivity(a);

    GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), sep);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb),
        tool_button("zoom-out-symbolic", "Zoom out (-)", G_CALLBACK(act_zoom_out), a));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb),
        tool_button("zoom-in-symbolic", "Zoom in (+)", G_CALLBACK(act_zoom_in), a));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb),
        tool_button("go-jump-symbolic", "Scroll to today", G_CALLBACK(act_today), a));

    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb),
        tool_button("help-about-symbolic", "Keyboard shortcuts (F1)", G_CALLBACK(act_help), a));

    GtkWidget *export_btn = gtk_button_new_with_label("Export…");
    gtk_widget_set_tooltip_text(export_btn, "Export to PDF, SVG or PNG (Ctrl+E)");
    gtk_widget_set_focus_on_click(export_btn, FALSE);
    g_signal_connect(export_btn, "clicked", G_CALLBACK(act_export), a);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), export_btn);

    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb),
        tool_button("document-save-symbolic", "Save (Ctrl+S)", G_CALLBACK(act_save), a));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb),
        tool_button("document-save-as-symbolic", "Save As", G_CALLBACK(act_save_as), a));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb),
        tool_button("document-open-symbolic", "Open (Ctrl+O)", G_CALLBACK(act_open), a));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb),
        tool_button("document-new-symbolic", "New (Ctrl+N)", G_CALLBACK(act_new), a));

    /* drawing areas */
    a->chart_area = gtk_drawing_area_new();
    gtk_widget_set_focusable(a->chart_area, TRUE);   /* hold focus here, not on a button */
    a->ruler_area = gtk_drawing_area_new();
    a->names_area = gtk_drawing_area_new();
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(a->chart_area), draw_chart, a, NULL);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(a->ruler_area), draw_ruler, a, NULL);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(a->names_area), draw_names, a, NULL);

    GtkWidget *chart_sw = new_pane(a->chart_area, GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    GtkWidget *ruler_sw = new_pane(a->ruler_area, GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
    GtkWidget *names_sw = new_pane(a->names_area, GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    a->chart_sw = GTK_SCROLLED_WINDOW(chart_sw);

    gtk_widget_set_size_request(ruler_sw, -1, HEADER_H);
    gtk_widget_set_size_request(names_sw, NAMES_W, -1);

    /* share adjustments for sticky header + sidebar */
    gtk_scrolled_window_set_hadjustment(GTK_SCROLLED_WINDOW(ruler_sw),
        gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(chart_sw)));
    gtk_scrolled_window_set_vadjustment(GTK_SCROLLED_WINDOW(names_sw),
        gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(chart_sw)));

    GtkWidget *corner = gtk_drawing_area_new();
    gtk_widget_set_size_request(corner, NAMES_W, HEADER_H);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_attach(GTK_GRID(grid), corner,   0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ruler_sw, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), names_sw, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), chart_sw, 1, 1, 1, 1);
    gtk_widget_set_hexpand(chart_sw, TRUE);
    gtk_widget_set_vexpand(chart_sw, TRUE);
    gtk_widget_set_hexpand(ruler_sw, TRUE);
    gtk_widget_set_vexpand(names_sw, TRUE);

    /* details panel along the bottom */
    a->detail_title = gtk_label_new(NULL);
    gtk_widget_set_halign(a->detail_title, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(a->detail_title), 0.0);

    a->detail_body = gtk_label_new(NULL);
    gtk_widget_set_halign(a->detail_body, GTK_ALIGN_START);
    gtk_widget_set_valign(a->detail_body, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(a->detail_body), 0.0);
    gtk_label_set_yalign(GTK_LABEL(a->detail_body), 0.0);
    gtk_label_set_wrap(GTK_LABEL(a->detail_body), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(a->detail_body), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_selectable(GTK_LABEL(a->detail_body), TRUE);

    GtkWidget *body_sw = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(body_sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(body_sw), a->detail_body);
    gtk_widget_set_vexpand(body_sw, TRUE);

    GtkWidget *details = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_margin_start(details, 12);
    gtk_widget_set_margin_end(details, 12);
    gtk_widget_set_margin_top(details, 8);
    gtk_widget_set_margin_bottom(details, 8);
    gtk_widget_set_size_request(details, -1, 116);
    gtk_widget_set_vexpand(details, FALSE);   /* don't compete with the chart for height */
    gtk_box_append(GTK_BOX(details), a->detail_title);
    gtk_box_append(GTK_BOX(details), body_sw);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(grid, TRUE);
    gtk_box_append(GTK_BOX(vbox), grid);
    gtk_box_append(GTK_BOX(vbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(vbox), details);
    gtk_window_set_child(GTK_WINDOW(win), vbox);

    /* gestures on the chart */
    GtkGesture *click = gtk_gesture_click_new();
    g_signal_connect(click, "pressed", G_CALLBACK(on_pressed), a);
    gtk_widget_add_controller(a->chart_area, GTK_EVENT_CONTROLLER(click));

    GtkGesture *nclick = gtk_gesture_click_new();
    g_signal_connect(nclick, "pressed", G_CALLBACK(on_names_pressed), a);
    gtk_widget_add_controller(a->names_area, GTK_EVENT_CONTROLLER(nclick));

    GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase(scroll, GTK_PHASE_CAPTURE);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), a);
    gtk_widget_add_controller(GTK_WIDGET(a->chart_sw), scroll);

    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin",  G_CALLBACK(on_drag_begin),  a);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), a);
    g_signal_connect(drag, "drag-end",    G_CALLBACK(on_drag_end),    a);
    gtk_widget_add_controller(a->chart_area, GTK_EVENT_CONTROLLER(drag));

    gtk_widget_set_has_tooltip(a->chart_area, TRUE);
    g_signal_connect(a->chart_area, "query-tooltip", G_CALLBACK(on_query_tooltip), a);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), a);
    gtk_widget_add_controller(win, keys);

    g_signal_connect(win, "close-request", G_CALLBACK(on_close_request), a);

    refresh_all(a);
    scroll_to_jul(a, today_jul());
    gtk_window_present(GTK_WINDOW(win));
    gtk_widget_grab_focus(a->chart_area);
}

static void app_shutdown(GApplication *gapp, gpointer ud)
{
    (void)gapp;
    App *a = ud;
    g_ptr_array_unref(a->tasks);
    g_ptr_array_unref(a->undo_stack);
    g_ptr_array_unref(a->redo_stack);
    g_free(a->drag_snapshot);
    g_free(a->filepath);
}

int main(int argc, char **argv)
{
    App a = { 0 };
    a.tasks = g_ptr_array_new_with_free_func(task_free);
    a.undo_stack = g_ptr_array_new_with_free_func(g_free);
    a.redo_stack = g_ptr_array_new_with_free_func(g_free);
    a.last_op = -1;
    a.next_id = 1;
    a.day_width = 18.0;
    a.row_h = ROW_H_DEFAULT;
    a.selected = NULL;

    /* Headless batch export:  gtkantt --export OUT.{pdf,svg,png} [--open IN.gantt] */
    const char *export_path = NULL, *in_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--export") && i + 1 < argc) export_path = argv[++i];
        else if (!strcmp(argv[i], "--open") && i + 1 < argc) in_path = argv[++i];
        else if (!strcmp(argv[i], "--row-height") && i + 1 < argc) { int rh = atoi(argv[++i]); a.row_h = CLAMP(rh, ROW_H_MIN, ROW_H_MAX); }
        else if (!strcmp(argv[i], "--day-width")  && i + 1 < argc) { double dw = atof(argv[++i]); a.day_width = CLAMP(dw, MIN_DAY_W, MAX_DAY_W); }
    }
    if (export_path) {
        if (in_path) {
            GError *err = NULL;
            if (!load_from_path(&a, in_path, &err)) {
                g_printerr("could not open %s: %s\n", in_path, err ? err->message : "?");
                return 1;
            }
        } else {
            load_sample(&a);
        }
        recalc_bounds(&a);
        ExportFmt fmt = EXP_PDF;
        char *lower = g_ascii_strdown(export_path, -1);
        if (g_str_has_suffix(lower, ".svg")) fmt = EXP_SVG;
        else if (g_str_has_suffix(lower, ".png")) fmt = EXP_PNG;
        g_free(lower);
        gboolean ok = export_chart(&a, export_path, fmt);
        g_printerr(ok ? "wrote %s\n" : "export failed: %s\n", export_path);
        g_ptr_array_unref(a.tasks);
        g_ptr_array_unref(a.undo_stack);
        g_ptr_array_unref(a.redo_stack);
        return ok ? 0 : 1;
    }

    load_sample(&a);
    a.app = gtk_application_new("net.cozzyd.Gtkantt", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(a.app, "activate", G_CALLBACK(activate), &a);
    g_signal_connect(a.app, "shutdown", G_CALLBACK(app_shutdown), &a);
    int status = g_application_run(G_APPLICATION(a.app), argc, argv);
    g_object_unref(a.app);
    return status;
}
