/* lattice-theme-json.c - JSON themes: a name, a variant and colours
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *     {
 *       "name": "My theme",
 *       "variant": "dark",
 *       "colors": { "window_bg_color": "#1b1030" }
 *     }
 *
 * The format to share: it can hold nothing but colours.  Every colour's
 * name is checked to be a plain identifier and every value to be a hex
 * colour, and the palette CSS is then written here from the checked
 * parts; no text of the file is ever copied into it.  One bad colour
 * refuses the whole file.
 */

#include "lattice.h"
#include "theme/lattice-theme-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* a theme is an object in an object: anything much deeper is refused
 * before it is parsed (json-glib before 1.10 recurses without a limit) */
#define JSON_MAX_DEPTH (16)

/* the longest colour name */
#define COLOR_NAME_MAX (64)

static gboolean
too_deep(
	const gchar *text
){
	const gchar *p;
	gboolean in_string = FALSE;
	guint depth = 0;

	for (p = text; *p != '\0'; p++)
	{
		if (in_string)
		{
			if (*p == '\\' && p[1] != '\0')
				p++;
			else if (*p == '"')
				in_string = FALSE;
		}
		else if (*p == '"')
			in_string = TRUE;
		else if (*p == '{' || *p == '[')
		{
			if (++depth > JSON_MAX_DEPTH)
				return TRUE;
		}
		else if ((*p == '}' || *p == ']') && depth > 0)
			depth--;
	}
	return FALSE;
}

/* A plain identifier: a letter or "_", then letters, digits and "_". */
static gboolean
is_color_name(
	const gchar *name
){
	gsize i;

	if (!g_ascii_isalpha(name[0]) && name[0] != '_')
		return FALSE;
	for (i = 1; name[i] != '\0'; i++)
	{
		if ((!g_ascii_isalnum(name[i]) && name[i] != '_') || i >= COLOR_NAME_MAX)
			return FALSE;
	}
	return TRUE;
}

/* The string member @key, or NULL when it is absent or not a string. */
static const gchar *
string_member(
	JsonObject  *object,
	const gchar *key
){
	JsonNode *node = json_object_get_member(object, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/*
 * palette_from_json:
 *
 * The palette CSS of the "colors" object, or NULL with @error set when
 * any name or value is not plain.
 */
static gchar *
palette_from_json(
	JsonObject  *colors,
	GError     **error
){
	g_autoptr(GList) names = json_object_get_members(colors);
	g_autoptr(GString) css = g_string_new(NULL);
	GList *l;

	for (l = names; l != NULL; l = l->next)
	{
		const gchar *name = l->data;
		g_autofree gchar *hex = NULL;

		if (!is_color_name(name))
		{
			g_autofree gchar *shown = lattice_theme_clean_text_internal(name, 40);

			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME,
			            "\"%s\" is not a colour name (only letters, digits and _)", shown);
			return NULL;
		}
		hex = lattice_theme_normalize_hex_internal(string_member(colors, name));
		if (hex == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME,
			            "The colour \"%s\" must be a hex colour such as \"#1b1030\"", name);
			return NULL;
		}
		g_string_append_printf(css, "@define-color %s %s;\n", name, hex);
	}
	if (css->len == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "\"colors\" is empty");
		return NULL;
	}
	return g_string_free(g_steal_pointer(&css), FALSE);
}

/* The top-level keys lattice does not know, as one clean line, or NULL. */
static gchar *
unknown_keys(
	JsonObject *root
){
	g_autoptr(GList) names = json_object_get_members(root);
	g_autoptr(GString) out = g_string_new(NULL);
	GList *l;

	for (l = names; l != NULL; l = l->next)
	{
		if (g_strcmp0(l->data, "name") == 0 || g_strcmp0(l->data, "variant") == 0 ||
		    g_strcmp0(l->data, "colors") == 0)
			continue;
		if (out->len > 0)
			g_string_append(out, ", ");
		g_string_append(out, l->data);
	}
	return out->len > 0 ? lattice_theme_clean_text_internal(out->str, 120) : NULL;
}

/* lattice_theme_parse_json_internal: see lattice-theme-private.h */
LatticeTheme *
lattice_theme_parse_json_internal(
	const gchar  *nick,
	const gchar  *text,
	gchar       **ignored,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *css = NULL;
	LatticeThemeVariant variant;
	const gchar *name;
	const gchar *value;
	JsonObject *root;
	JsonNode *node;

	if (too_deep(text))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "The JSON is nested too deep for a theme");
		return NULL;
	}
	parser = json_parser_new();
#if JSON_CHECK_VERSION(1, 10, 0)
	json_parser_set_strict(parser, TRUE);
#endif
	/* json-glib's own message may quote the file: the line is enough */
	if (!json_parser_load_from_data(parser, text, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "Not valid JSON (line %u)",
		            json_parser_get_current_line(parser));
		return NULL;
	}
	node = json_parser_get_root(parser);
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME,
		                    "A JSON theme is an object with \"name\", \"variant\" and \"colors\"");
		return NULL;
	}
	root = json_node_get_object(node);

	name = string_member(root, "name");
	label = lattice_theme_clean_text_internal(name, LATTICE_THEME_MAX_LABEL + 1);
	if (*label == '\0' || g_utf8_strlen(label, -1) > LATTICE_THEME_MAX_LABEL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "\"name\" must be a text of 1 to %d characters",
		            LATTICE_THEME_MAX_LABEL);
		return NULL;
	}
	value = string_member(root, "variant");
	if (g_strcmp0(value, "light") == 0)
		variant = LATTICE_THEME_VARIANT_LIGHT;
	else if (g_strcmp0(value, "dark") == 0)
		variant = LATTICE_THEME_VARIANT_DARK;
	else
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "\"variant\" must be \"light\" or \"dark\"");
		return NULL;
	}
	node = json_object_get_member(root, "colors");
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME,
		                    "\"colors\" must be an object of colour names and hex colours");
		return NULL;
	}
	css = palette_from_json(json_node_get_object(node), error);
	if (css == NULL)
		return NULL;
	if (ignored != NULL)
		*ignored = unknown_keys(root);
	return lattice_theme_new_from_css(nick, label, variant, css);
}
