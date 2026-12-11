/* test-widget-data.c - widget data, actions and types
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeWidgetData read from a plugin's JSON: every kind, every limit
 * (size, nesting, items, columns, series, string length), bad input
 * (not JSON, not an object, unknown kind, control characters, a command
 * action, a file: link), and the text drawing the terminal uses.
 * LatticeWidgetAction's checks (ids, schemes, command names).
 * LatticeWidgetType and LatticeWidgetField: ids, setting checks, defaults
 * and check_config().
 */

#include <lattice.h>
#include <string.h>

/* ── actions ─────────────────────────────────────────────────────────── */

static void
test_action_checks(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeWidgetAction) a = NULL;
	g_autofree gchar *text = NULL;

	a = lattice_widget_action_new_open_room("!room:example.org", &error);
	g_assert_no_error(error);
	g_assert_cmpint(lattice_widget_action_get_kind(a), ==, LATTICE_WIDGET_ACTION_OPEN_ROOM);
	g_assert_cmpstr(lattice_widget_action_get_room_id(a), ==, "!room:example.org");
	g_assert_false(lattice_widget_action_needs_confirmation(a));
	g_clear_pointer(&a, lattice_widget_action_unref);

	/* not a room id */
	g_assert_null(lattice_widget_action_new_open_room("#alias:example.org", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_action_new_open_event("!room:example.org", "not-an-event", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* links: http(s), mailto, matrix only; always confirmed */
	a = lattice_widget_action_new_open_uri("https://gitlab.com/a/b/-/issues/1", &error);
	g_assert_no_error(error);
	g_assert_true(lattice_widget_action_needs_confirmation(a));
	text = lattice_widget_action_describe(a);
	g_assert_cmpstr(text, ==, "Open https://gitlab.com/a/b/-/issues/1");
	g_clear_pointer(&a, lattice_widget_action_unref);
	a = lattice_widget_action_new_open_uri("MAILTO:someone@example.org", &error);
	g_assert_no_error(error);
	g_clear_pointer(&a, lattice_widget_action_unref);
	g_assert_null(lattice_widget_action_new_open_uri("file:///etc/passwd", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_action_new_open_uri("javascript:alert(1)", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_action_new_open_uri("https://a.example/\nrm", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* commands: a name of [a-z0-9-], one line */
	a = lattice_widget_action_new_run_command("switch-room !a:b", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_widget_action_get_command(a), ==, "switch-room !a:b");
	g_clear_pointer(&a, lattice_widget_action_unref);
	g_assert_null(lattice_widget_action_new_run_command("Bad;rm -rf", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_action_new_run_command("threads\nquit", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* plugin actions */
	a = lattice_widget_action_new_plugin("close", "42", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_widget_action_get_id(a), ==, "close");
	g_assert_cmpstr(lattice_widget_action_get_payload(a), ==, "42");
	g_clear_pointer(&a, lattice_widget_action_unref);
	g_assert_null(lattice_widget_action_new_plugin("", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── JSON, each kind ─────────────────────────────────────────────────── */

static LatticeWidgetData *
parse_ok(
	const gchar *json
){
	g_autoptr(GError) error = NULL;
	LatticeWidgetData *data = lattice_widget_data_new_from_json(json, -1, &error);

	g_assert_no_error(error);
	g_assert_nonnull(data);
	return data;
}

static void
parse_bad(
	const gchar *json,
	const gchar *needle
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_from_json(json, -1, &error);

	g_assert_null(data);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	if (needle != NULL && strstr(error->message, needle) == NULL)
		g_error("\"%s\" does not mention \"%s\"", error->message, needle);
}

static void
test_json_list(void)
{
	g_autoptr(LatticeWidgetData) data = NULL;
	LatticeWidgetItem *item;
	LatticeWidgetAction *action;

	data = parse_ok("{\"kind\": \"list\", \"footer\": \"3 more\", \"items\": ["
	                "{\"title\": \"Fix the\\nbuild\", \"subtitle\": \"#12\", \"badge\": \"open\", "
	                " \"icon\": \"bug-symbolic\", \"time\": 1765000000,"
	                " \"action\": {\"type\": \"uri\", \"uri\": \"https://gitlab.com/a/b/-/issues/12\"}},"
	                "{\"title\": \"Second\", \"icon\": \"../../etc/passwd\","
	                " \"action\": {\"type\": \"plugin\", \"id\": \"close\", \"payload\": \"12\"}}]}");
	g_assert_cmpint(lattice_widget_data_get_kind(data), ==, LATTICE_WIDGET_DATA_LIST);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, 2);
	g_assert_cmpstr(lattice_widget_data_get_footer(data), ==, "3 more");
	item = lattice_widget_data_get_item(data, 0);
	/* a title is one line */
	g_assert_cmpstr(lattice_widget_item_get_title(item), ==, "Fix the build");
	g_assert_cmpstr(lattice_widget_item_get_subtitle(item), ==, "#12");
	g_assert_cmpstr(lattice_widget_item_get_badge(item), ==, "open");
	g_assert_cmpstr(lattice_widget_item_get_icon(item), ==, "bug-symbolic");
	g_assert_cmpint(lattice_widget_item_get_time(item), ==, 1765000000);
	{
		g_autoptr(LatticeWidgetData) iso = parse_ok("{\"kind\": \"list\", \"items\": [{\"title\": \"a\", "
		                                            "\"time\": \"2026-12-10T10:00:00Z\"}, {\"title\": \"b\", "
		                                            "\"time\": \"not a date\"}]}");

		/* ISO 8601 works too; a string that is no date is no time */
		g_assert_cmpint(lattice_widget_item_get_time(lattice_widget_data_get_item(iso, 0)), ==, 1796896800);
		g_assert_cmpint(lattice_widget_item_get_time(lattice_widget_data_get_item(iso, 1)), ==, 0);
	}
	action = lattice_widget_item_get_action(item);
	g_assert_cmpint(lattice_widget_action_get_kind(action), ==, LATTICE_WIDGET_ACTION_OPEN_URI);
	/* an icon is a name, never a path */
	item = lattice_widget_data_get_item(data, 1);
	g_assert_null(lattice_widget_item_get_icon(item));
	g_assert_cmpint(lattice_widget_action_get_kind(lattice_widget_item_get_action(item)), ==,
	                LATTICE_WIDGET_ACTION_PLUGIN);
	g_assert_null(lattice_widget_data_get_item(data, 2));
}

static void
test_json_kinds(void)
{
	g_autoptr(LatticeWidgetData) stat = NULL;
	g_autoptr(LatticeWidgetData) table = NULL;
	g_autoptr(LatticeWidgetData) chart = NULL;
	g_autoptr(LatticeWidgetData) progress = NULL;
	g_autoptr(LatticeWidgetData) text = NULL;
	g_autoptr(LatticeWidgetData) kv = NULL;
	g_autoptr(LatticeWidgetData) empty = NULL;
	g_autoptr(LatticeWidgetData) error = NULL;

	stat = parse_ok("{\"kind\": \"stat\", \"value\": 42, \"label\": \"open issues\", \"delta\": \"+3\", "
	                "\"trend\": \"up\"}");
	g_assert_cmpint(lattice_widget_data_get_kind(stat), ==, LATTICE_WIDGET_DATA_STAT);
	g_assert_cmpstr(lattice_widget_data_get_text(stat), ==, "42");
	g_assert_cmpstr(lattice_widget_data_get_stat_label(stat), ==, "open issues");
	g_assert_cmpstr(lattice_widget_data_get_stat_delta(stat), ==, "+3");
	g_assert_cmpint(lattice_widget_data_get_stat_trend(stat), ==, 1);

	table = parse_ok("{\"kind\": \"table\", \"columns\": [\"room\", \"n\"], \"rows\": [[\"a\", 3], [\"b\"]],"
	                 " \"row_actions\": [{\"type\": \"room\", \"room_id\": \"!a:b\"}, null]}");
	g_assert_cmpuint(lattice_widget_data_get_n_columns(table), ==, 2);
	g_assert_cmpuint(lattice_widget_data_get_n_rows(table), ==, 2);
	g_assert_cmpstr(lattice_widget_data_get_cell(table, 0, 1), ==, "3");
	/* a short row is padded */
	g_assert_cmpstr(lattice_widget_data_get_cell(table, 1, 1), ==, "");
	g_assert_nonnull(lattice_widget_data_get_row_action(table, 0));
	g_assert_null(lattice_widget_data_get_row_action(table, 1));
	g_assert_null(lattice_widget_data_get_cell(table, 5, 0));

	chart = parse_ok("{\"kind\": \"chart\", \"chart\": \"line\", \"labels\": [\"mon\", \"tue\", \"wed\"],"
	                 " \"series\": [{\"name\": \"msgs\", \"values\": [3, 1.5]}]}");
	g_assert_cmpstr(lattice_widget_data_get_chart_kind(chart), ==, "line");
	g_assert_cmpuint(lattice_widget_data_get_n_labels(chart), ==, 3);
	g_assert_cmpuint(lattice_widget_data_get_n_series(chart), ==, 1);
	g_assert_cmpstr(lattice_widget_data_get_series_name(chart, 0), ==, "msgs");
	g_assert_cmpfloat(lattice_widget_data_get_value(chart, 0, 1), ==, 1.5);
	/* a missing value is 0 */
	g_assert_cmpfloat(lattice_widget_data_get_value(chart, 0, 2), ==, 0.0);

	progress = parse_ok("{\"kind\": \"progress\", \"value\": 7.5, \"label\": \"sprint\"}");
	/* clamped */
	g_assert_cmpfloat(lattice_widget_data_get_fraction(progress), ==, 1.0);
	g_assert_cmpstr(lattice_widget_data_get_text(progress), ==, "sprint");

	text = parse_ok("{\"kind\": \"text\", \"text\": \"one\\ntwo\\u0007\"}");
	g_assert_cmpstr(lattice_widget_data_get_text(text), ==, "one\ntwo ");

	kv = parse_ok("{\"kind\": \"key_value\", \"items\": [{\"title\": \"members\", \"value\": \"12\"}]}");
	g_assert_cmpint(lattice_widget_data_get_kind(kv), ==, LATTICE_WIDGET_DATA_KEY_VALUE);
	g_assert_cmpstr(lattice_widget_item_get_value(lattice_widget_data_get_item(kv, 0)), ==, "12");

	empty = parse_ok("{\"kind\": \"empty\", \"text\": \"No issues\"}");
	g_assert_cmpint(lattice_widget_data_get_kind(empty), ==, LATTICE_WIDGET_DATA_EMPTY);
	error = parse_ok("{\"kind\": \"error\"}");
	g_assert_cmpint(lattice_widget_data_get_kind(error), ==, LATTICE_WIDGET_DATA_ERROR);
	g_assert_nonnull(lattice_widget_data_get_text(error));
}

/* ── JSON, refused ───────────────────────────────────────────────────── */

static void
test_json_bad(void)
{
	g_autoptr(GString) deep = g_string_new("{\"kind\": \"text\", \"x\": ");
	g_autoptr(GString) big = g_string_new("{\"kind\": \"text\", \"text\": \"");
	g_autoptr(GString) many = g_string_new("{\"kind\": \"list\", \"items\": [");
	g_autoptr(GString) wide = g_string_new("{\"kind\": \"table\", \"columns\": [");
	g_autoptr(GString) series = g_string_new("{\"kind\": \"chart\", \"labels\": [\"a\"], \"series\": [");
	g_autoptr(GString) longstr = g_string_new("{\"kind\": \"list\", \"items\": [{\"title\": \"");
	g_autoptr(GError) error = NULL;
	guint i;

	parse_bad("not json", "not JSON");
	parse_bad("[1, 2]", "object");
	parse_bad("{\"kind\": \"html\"}", "kind");
	parse_bad("{\"items\": []}", "kind");
	parse_bad("{\"kind\": \"list\", \"items\": [3]}", "item");
	parse_bad("{\"kind\": \"list\", \"items\": [{\"title\": \"x\", \"action\": {\"type\": \"command\", "
	          "\"command\": \"leave-room\"}}]}", "action");
	parse_bad("{\"kind\": \"list\", \"items\": [{\"title\": \"x\", \"action\": {\"type\": \"uri\", "
	          "\"uri\": \"file:///etc/shadow\"}}]}", "URI");
	parse_bad("{\"kind\": \"table\", \"columns\": [\"a\"], \"rows\": [\"not a row\"]}", "row");

	/* nesting past the limit never reaches the parser */
	for (i = 0; i < 100; i++)
		g_string_append_c(deep, '[');
	for (i = 0; i < 100; i++)
		g_string_append_c(deep, ']');
	g_string_append_c(deep, '}');
	parse_bad(deep->str, "nested");

	/* size */
	while (big->len <= LATTICE_WIDGET_DATA_JSON_MAX)
		g_string_append(big, "xxxxxxxxxxxxxxxx");
	g_string_append(big, "\"}");
	parse_bad(big->str, "bytes");

	/* counts */
	for (i = 0; i <= LATTICE_WIDGET_DATA_MAX_ITEMS; i++)
		g_string_append_printf(many, "%s{\"title\": \"%u\"}", i > 0 ? "," : "", i);
	g_string_append(many, "]}");
	parse_bad(many->str, "items");
	for (i = 0; i <= LATTICE_WIDGET_DATA_MAX_COLUMNS; i++)
		g_string_append_printf(wide, "%s\"c%u\"", i > 0 ? "," : "", i);
	g_string_append(wide, "]}");
	parse_bad(wide->str, "columns");
	for (i = 0; i <= LATTICE_WIDGET_DATA_MAX_SERIES; i++)
		g_string_append_printf(series, "%s{\"name\": \"s%u\", \"values\": [1]}", i > 0 ? "," : "", i);
	g_string_append(series, "]}");
	parse_bad(series->str, "series");

	/* one string over the cap */
	for (i = 0; i <= LATTICE_WIDGET_DATA_STRING_MAX; i++)
		g_string_append_c(longstr, 'y');
	g_string_append(longstr, "\"}]}");
	parse_bad(longstr->str, "longer");

	/* not UTF-8, an embedded NUL */
	g_assert_null(lattice_widget_data_new_from_json("{\"kind\": \"text\", \"text\": \"\xff\"}", -1, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_data_new_from_json("{\"kind\"\0: 1}", 12, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_data_new_from_json(NULL, -1, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── building in C ───────────────────────────────────────────────────── */

static void
test_builders(void)
{
	static const gchar * const columns[] = { "a", "b", NULL };
	static const gchar * const row[] = { "1", NULL };
	static const gchar * const labels[] = { "x", "y", NULL };
	static const gdouble values[] = { 1, 2, 3 };
	g_autoptr(LatticeWidgetData) list = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LINKS);
	g_autoptr(LatticeWidgetData) table = lattice_widget_data_new_table(columns);
	g_autoptr(LatticeWidgetData) chart = lattice_widget_data_new_chart("pie", labels);
	g_autoptr(LatticeWidgetItem) item = lattice_widget_item_new("title");
	guint i;

	for (i = 0; i < LATTICE_WIDGET_DATA_MAX_ITEMS; i++)
		g_assert_true(lattice_widget_data_add_item(list, item));
	/* the cap */
	g_assert_false(lattice_widget_data_add_item(list, item));
	g_assert_cmpuint(lattice_widget_data_get_n_items(list), ==, LATTICE_WIDGET_DATA_MAX_ITEMS);

	g_assert_true(lattice_widget_data_add_row(table, row, NULL));
	g_assert_cmpstr(lattice_widget_data_get_cell(table, 0, 0), ==, "1");
	g_assert_cmpstr(lattice_widget_data_get_cell(table, 0, 1), ==, "");

	/* an unknown chart kind is a bar chart; extra values are cut */
	g_assert_cmpstr(lattice_widget_data_get_chart_kind(chart), ==, "bar");
	g_assert_true(lattice_widget_data_add_series(chart, "s", values, 3));
	g_assert_cmpfloat(lattice_widget_data_get_value(chart, 0, 1), ==, 2.0);
	g_assert_cmpfloat(lattice_widget_data_get_value(chart, 0, 2), ==, 0.0);
	for (i = 1; i < LATTICE_WIDGET_DATA_MAX_SERIES; i++)
		g_assert_true(lattice_widget_data_add_series(chart, "s", values, 2));
	g_assert_false(lattice_widget_data_add_series(chart, "s", values, 2));
}

/* ── text drawing ────────────────────────────────────────────────────── */

/* every line of @text is exactly @width cells (ASCII here) and there are at most @height */
static void
assert_box(
	const gchar *text,
	guint        width,
	guint        height
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint n = g_strv_length(lines);
	guint i;

	/* the text ends in a newline: the last split piece is empty */
	g_assert_cmpstr(lines[n - 1], ==, "");
	g_assert_cmpuint(n - 1, <=, height);
	for (i = 0; i + 1 < n; i++)
		g_assert_cmpuint(g_utf8_strlen(lines[i], -1), ==, width);
}

/*
 * svg_has_no_live_markup:
 *
 * Whether @svg holds no element but the chart's own and no attribute
 * that could run anything: the hostile corpus must arrive as text.
 */
static void
assert_svg_inert(
	const gchar *svg
){
	static const gchar *const tags[] = { "svg", "rect", "title", "text", "line", "polyline", "circle", NULL };
	const gchar *p;

	g_assert_nonnull(svg);
	g_assert_true(g_str_has_prefix(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\""));
	g_assert_true(g_str_has_suffix(svg, "</svg>"));
	/* escaped text holds no < or >, so every < opens one of our tags,
	 * and inside a tag there is no event handler, link or style */
	for (p = strchr(svg, '<'); p != NULL; p = strchr(p + 1, '<'))
	{
		const gchar *end = strchr(p, '>');
		const gchar *name = p + 1 + (p[1] == '/' ? 1 : 0);
		g_autofree gchar *tag = NULL;
		gsize len = strcspn(name, " />");
		guint i;
		gboolean known = FALSE;

		g_assert_nonnull(end);
		tag = g_strndup(p, (gsize)(end - p));
		for (i = 0; tags[i] != NULL; i++)
			known = known || (strlen(tags[i]) == len && strncmp(name, tags[i], len) == 0);
		if (!known || strstr(tag, " on") != NULL || strstr(tag, "href") != NULL || strstr(tag, "style") != NULL ||
		    strstr(tag, "javascript") != NULL)
			g_error("SVG holds a live tag %s in %s", tag, svg);
	}
}

/* The SVG chart: classes for colour, escaped labels, numbers only in attributes. */
static void
test_render_svg(void)
{
	static const gchar *const hostile[] = {
		"<script>alert(1)</script>", "\"><img src=x onerror=alert(1)>", "' onload='alert(1)",
		"</text><foreignObject><iframe src=javascript:alert(1)>", "a&b<c>d", NULL };
	const gchar *labels[] = { NULL, NULL, NULL, NULL, NULL, NULL };
	const gdouble values[] = { 3.0, -2.0, 1.0 / 0.0, 0.0 / 0.0, 7.5 };
	static const gchar *const kinds[] = { "bar", "hbar", "line", "pie", NULL };
	guint i;
	guint k;

	for (i = 0; hostile[i] != NULL; i++)
		labels[i] = hostile[i];
	for (k = 0; kinds[k] != NULL; k++)
	{
		g_autoptr(LatticeWidgetData) chart = lattice_widget_data_new_chart(kinds[k], labels);
		g_autofree gchar *svg = NULL;

		g_assert_true(lattice_widget_data_add_series(chart, "<b onmouseover=x>series</b>", values, 5));
		g_assert_true(lattice_widget_data_add_series(chart, "two", values, 5));
		svg = lattice_widget_data_render_svg(chart, 480, 200);
		assert_svg_inert(svg);
		/* the labels are there, escaped */
		g_assert_nonnull(strstr(svg, "&lt;script&gt;"));
		g_assert_nonnull(strstr(svg, "a&amp;b&lt;c&gt;d"));
		g_assert_nonnull(strstr(svg, "class=\"series-1\""));
		/* a non-finite value is drawn, as 0 */
		g_assert_null(strstr(svg, "nan"));
		g_assert_null(strstr(svg, "=\"inf"));
	}
	/* progress, an empty chart, and data that is not a chart */
	{
		g_autoptr(LatticeWidgetData) progress = lattice_widget_data_new_progress(2.0, "<script>");
		g_autoptr(LatticeWidgetData) empty = lattice_widget_data_new_chart("bar", NULL);
		g_autoptr(LatticeWidgetData) text = lattice_widget_data_new_text("<script>");
		g_autofree gchar *a = lattice_widget_data_render_svg(progress, 10, 10);
		g_autofree gchar *b = lattice_widget_data_render_svg(empty, 300, 100);
		g_autofree gchar *c = lattice_widget_data_render_svg(text, 300, 100);

		assert_svg_inert(a);
		g_assert_nonnull(strstr(a, "aria-label=\"100 percent\""));
		assert_svg_inert(b);
		g_assert_nonnull(strstr(b, "no data"));
		g_assert_null(c);
	}
}

static void
test_render_text(void)
{
	g_autoptr(LatticeWidgetData) list = parse_ok("{\"kind\": \"list\", \"items\": ["
	                                             "{\"title\": \"a very long title that will not fit\", \"badge\": \"3\"},"
	                                             "{\"title\": \"b\", \"subtitle\": \"sub\"}], \"footer\": \"more\"}");
	g_autoptr(LatticeWidgetData) chart = parse_ok("{\"kind\": \"chart\", \"labels\": [\"a\", \"b\"],"
	                                              " \"series\": [{\"values\": [10, 5]}]}");
	g_autoptr(LatticeWidgetData) stat = lattice_widget_data_new_stat("42", "open", "-1", -1);
	g_autoptr(LatticeWidgetData) text = lattice_widget_data_new_text("one two three four five six seven");
	g_autoptr(LatticeWidgetData) progress = lattice_widget_data_new_progress(0.5, "half");
	g_autofree gchar *list_text = lattice_widget_data_render_text(list, 20, 10);
	g_autofree gchar *chart_text = lattice_widget_data_render_text(chart, 30, 10);
	g_autofree gchar *stat_text = lattice_widget_data_render_text(stat, 20, 10);
	g_autofree gchar *text_text = lattice_widget_data_render_text(text, 10, 2);
	g_autofree gchar *progress_text = lattice_widget_data_render_text(progress, 20, 5);
	g_autofree gchar *tiny = lattice_widget_data_render_text(list, 20, 1);

	assert_box(list_text, 20, 10);
	g_assert_nonnull(strstr(list_text, "\xe2\x80\xa6"));  /* cut with … */
	g_assert_nonnull(strstr(list_text, "  sub"));
	g_assert_nonnull(strstr(list_text, "more"));
	assert_box(chart_text, 30, 10);
	g_assert_nonnull(strstr(chart_text, "\xe2\x96\x88"));  /* a bar */
	assert_box(stat_text, 20, 10);
	g_assert_true(g_str_has_prefix(stat_text, "42 -1 \xe2\x96\xbc"));
	/* wrapped, then cut at the height */
	assert_box(text_text, 10, 2);
	g_assert_true(g_str_has_prefix(text_text, "one two th"));
	assert_box(progress_text, 20, 5);
	g_assert_nonnull(strstr(progress_text, "50%"));
	assert_box(tiny, 20, 1);
}

/* ── types and settings ──────────────────────────────────────────────── */

static void
test_type_and_fields(void)
{
	static const gchar * const choices[] = { "auto", "table", "chart", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeWidgetType) type = NULL;
	g_autoptr(LatticeWidgetField) query = NULL;
	g_autoptr(LatticeWidgetField) display = NULL;
	g_autoptr(LatticeWidgetField) limit = NULL;
	g_autoptr(LatticeWidgetField) url = NULL;
	g_autoptr(LatticeWidgetField) flag = NULL;
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GHashTable) checked = NULL;
	gchar *normalized = NULL;

	/* ids */
	g_assert_true(lattice_widget_type_validate_id("lql.query", NULL));
	g_assert_true(lattice_widget_type_validate_id("plugin.gh-issue.assigned", NULL));
	g_assert_false(lattice_widget_type_validate_id("noscope", NULL));
	g_assert_false(lattice_widget_type_validate_id("Upper.case", NULL));
	g_assert_false(lattice_widget_type_validate_id(".lead", NULL));
	g_assert_null(lattice_widget_type_new("lql.query", "Q", NULL, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	type = lattice_widget_type_new("lql.query", "LQL query", "Runs a query", LATTICE_WIDGET_CONTEXT_DASHBOARD |
	                               LATTICE_WIDGET_CONTEXT_ROOM, &error);
	g_assert_no_error(error);
	lattice_widget_type_set_icon(type, "../x");
	g_assert_null(lattice_widget_type_get_icon(type));
	lattice_widget_type_set_icon(type, "system-search-symbolic");
	g_assert_cmpstr(lattice_widget_type_get_icon(type), ==, "system-search-symbolic");
	/* refresh is clamped; the default never below the minimum */
	lattice_widget_type_set_refresh(type, 5, 30);
	g_assert_cmpuint(lattice_widget_type_get_min_refresh(type), ==, 30);
	g_assert_cmpuint(lattice_widget_type_get_default_refresh(type), ==, 30);
	lattice_widget_type_set_size(type, 40, 0);
	g_assert_cmpuint(lattice_widget_type_get_default_width(type), ==, LATTICE_WIDGET_MAX_SPAN);
	g_assert_cmpuint(lattice_widget_type_get_default_height(type), ==, 1);

	/* fields */
	g_assert_null(lattice_widget_field_new("Bad Key", LATTICE_WIDGET_FIELD_TEXT, "x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	query = lattice_widget_field_new("query", LATTICE_WIDGET_FIELD_QUERY, "Query", NULL);
	display = lattice_widget_field_new("display", LATTICE_WIDGET_FIELD_CHOICE, "Show as", NULL);
	lattice_widget_field_set_choices(display, choices);
	g_assert_cmpstr(lattice_widget_field_get_default(display), ==, "auto");
	limit = lattice_widget_field_new("limit", LATTICE_WIDGET_FIELD_INT, "Rows", NULL);
	lattice_widget_field_set_range(limit, 1, 50);
	g_assert_true(lattice_widget_field_set_default(limit, "10", NULL));
	g_assert_false(lattice_widget_field_set_default(limit, "99", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	url = lattice_widget_field_new("feed", LATTICE_WIDGET_FIELD_URL, "Feed", NULL);
	flag = lattice_widget_field_new("unread_only", LATTICE_WIDGET_FIELD_TOGGLE, "Unread only", NULL);
	g_assert_cmpstr(lattice_widget_field_get_default(flag), ==, "false");
	g_assert_true(lattice_widget_type_add_field(type, query));
	g_assert_true(lattice_widget_type_add_field(type, display));
	g_assert_true(lattice_widget_type_add_field(type, limit));
	g_assert_true(lattice_widget_type_add_field(type, url));
	g_assert_true(lattice_widget_type_add_field(type, flag));
	/* a second field with the same key */
	g_assert_false(lattice_widget_type_add_field(type, query));
	g_assert_cmpuint(lattice_widget_type_get_n_fields(type), ==, 5);

	/* checks */
	g_assert_true(lattice_widget_field_check(query, "messages\n| limit 5", NULL, NULL));
	g_assert_false(lattice_widget_field_check(display, "pie", NULL, NULL));
	g_assert_true(lattice_widget_field_check(limit, "007", &normalized, NULL));
	g_assert_cmpstr(normalized, ==, "7");
	g_free(normalized);
	g_assert_true(lattice_widget_field_check(flag, "Yes", &normalized, NULL));
	g_assert_cmpstr(normalized, ==, "true");
	g_free(normalized);
	g_assert_false(lattice_widget_field_check(flag, "maybe", NULL, NULL));
	g_assert_true(lattice_widget_field_check(url, "https://example.org/feed.xml", NULL, NULL));
	g_assert_true(lattice_widget_field_check(url, "", NULL, NULL));
	g_assert_false(lattice_widget_field_check(url, "http://example.org/feed.xml", NULL, NULL));
	g_assert_false(lattice_widget_field_check(url, "file:///etc/passwd", NULL, NULL));
	g_assert_false(lattice_widget_field_check(display, "auto\n", NULL, NULL));

	/* a configuration: defaults filled in, unknown keys dropped, bad values refused */
	g_hash_table_insert(config, "query", "rooms");
	g_hash_table_insert(config, "stranger", "x");
	checked = lattice_widget_type_check_config(type, config, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(g_hash_table_lookup(checked, "query"), ==, "rooms");
	g_assert_cmpstr(g_hash_table_lookup(checked, "display"), ==, "auto");
	g_assert_cmpstr(g_hash_table_lookup(checked, "limit"), ==, "10");
	g_assert_false(g_hash_table_contains(checked, "stranger"));
	g_hash_table_insert(config, "limit", "500");
	g_assert_null(lattice_widget_type_check_config(type, config, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* ── from a search result ────────────────────────────────────────────── */

typedef struct
{
	GMainLoop          *loop;
	LatticeQueryResult *result;
} QueryWait;

static void
on_query(
	GObject      *source,
	GAsyncResult *res,
	gpointer      user_data
){
	QueryWait *wait = user_data;
	g_autoptr(GError) error = NULL;

	wait->result = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), res, &error);
	g_assert_no_error(error);
	g_main_loop_quit(wait->loop);
}

static LatticeQueryResult *
run_query(
	LatticeApp  *app,
	const gchar *query
){
	QueryWait wait = { g_main_loop_new(NULL, FALSE), NULL };

	lattice_query_engine_run_async(lattice_app_get_query_engine(app), query, NULL, on_query, &wait);
	g_main_loop_run(wait.loop);
	g_main_loop_unref(wait.loop);
	return wait.result;
}

static void
test_from_query(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeQueryResult) rooms = NULL;
	g_autoptr(LatticeQueryResult) count = NULL;
	g_autoptr(LatticeQueryResult) chart = NULL;
	g_autoptr(LatticeWidgetData) table = NULL;
	g_autoptr(LatticeWidgetData) list = NULL;
	g_autoptr(LatticeWidgetData) stat = NULL;
	g_autoptr(LatticeWidgetData) bars = NULL;

	lattice_app_activate_demo(app);
	rooms = run_query(app, "rooms | sort name | fields name, room_id");
	table = lattice_widget_data_new_from_query_result(rooms, NULL);
	g_assert_cmpint(lattice_widget_data_get_kind(table), ==, LATTICE_WIDGET_DATA_TABLE);
	g_assert_cmpuint(lattice_widget_data_get_n_columns(table), ==, 2);
	g_assert_cmpuint(lattice_widget_data_get_n_rows(table), ==, lattice_query_result_get_n_rows(rooms));
	/* a room row opens the room */
	g_assert_nonnull(lattice_widget_data_get_row_action(table, 0));
	list = lattice_widget_data_new_from_query_result(rooms, "list");
	g_assert_cmpint(lattice_widget_data_get_kind(list), ==, LATTICE_WIDGET_DATA_LIST);
	g_assert_cmpstr(lattice_widget_item_get_title(lattice_widget_data_get_item(list, 0)), ==,
	                lattice_query_result_get_cell(rooms, 0, 0));

	count = run_query(app, "rooms | summarize n = count()");
	stat = lattice_widget_data_new_from_query_result(count, "auto");
	g_assert_cmpint(lattice_widget_data_get_kind(stat), ==, LATTICE_WIDGET_DATA_STAT);
	g_assert_cmpstr(lattice_widget_data_get_stat_label(stat), ==, "n");

	chart = run_query(app, "messages | summarize n = count(), by: {sender_name} | sort n DESC"
	                       " | chart bar, x: sender_name, y: n");
	bars = lattice_widget_data_new_from_query_result(chart, NULL);
	g_assert_cmpint(lattice_widget_data_get_kind(bars), ==, LATTICE_WIDGET_DATA_CHART);
	g_assert_cmpuint(lattice_widget_data_get_n_series(bars), ==, 1);
	g_assert_cmpuint(lattice_widget_data_get_n_labels(bars), ==, lattice_query_result_get_n_rows(chart));
}

static void
test_relative_label(void)
{
	static const struct
	{
		gint64       delta;
		const gchar *label;
	} cases[] = {
		{ 0, "now" }, { 59, "now" }, { 300, "5 min ago" }, { -300, "in 5 min" }, { 7200, "2 h ago" },
		{ -7200, "in 2 h" }, { 90000, "yesterday" }, { -90000, "tomorrow" }, { 4 * 86400, "4 days ago" },
		{ -4 * 86400, "in 4 days" },
	};
	gint64 now = 1796896800;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *label = lattice_text_relative_label(now - cases[i].delta, now);

		g_assert_cmpstr(label, ==, cases[i].label);
	}
	/* a month back: the date */
	{
		g_autofree gchar *label = lattice_text_relative_label(now - 40 * 86400, now);

		g_assert_nonnull(strchr(label, ' '));
		g_assert_null(strstr(label, "ago"));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/widget/action/checks", test_action_checks);
	g_test_add_func("/widget/data/json-list", test_json_list);
	g_test_add_func("/widget/data/json-kinds", test_json_kinds);
	g_test_add_func("/widget/data/json-bad", test_json_bad);
	g_test_add_func("/widget/data/builders", test_builders);
	g_test_add_func("/widget/data/render-text", test_render_text);
	g_test_add_func("/widget/data/from-query", test_from_query);
	g_test_add_func("/widget/type/fields", test_type_and_fields);
	g_test_add_func("/widget/relative-label", test_relative_label);
	g_test_add_func("/widget/data/render-svg", test_render_svg);
	return g_test_run();
}
