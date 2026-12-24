/* lattice-scene.c - how the libregnum frontend looks and moves
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A theme says which colours; a scene says what they are painted on: the
 * moving background, the material of the panels, how fast things settle
 * and which particles fly when a message is sent.  Any scene works with
 * any theme.
 *
 * A scene is a YAML file with one level of sections.  Every key is a row of
 * the table below, which gives its type, its limits and its meaning; the
 * same table validates files and describes them (docs/frontends/lrg/
 * scenes.org).  A key a file leaves out comes from the scene it `extends`,
 * by default LATTICE_SCENE_DEFAULT.  A wrong value is a warning and falls
 * back the same way, so a typo never costs the whole scene.
 *
 * Nothing here draws.  A shader is only read as text from beside the scene
 * file; a scene never comes from a room or the network.
 */

#include "lattice.h"
#include "lattice-scenes.h"

#include <string.h>
#include <yaml-glib.h>

/* How many scenes may extend one another */
#define MAX_DEPTH (8)

#define NUM LATTICE_SCENE_KEY_NUMBER
#define CHO LATTICE_SCENE_KEY_CHOICE
#define COL LATTICE_SCENE_KEY_COLOR
#define EFF LATTICE_SCENE_KEY_EFFECT

#define EFFECTS   "none|nebula|hologrid|flow|caustics|plasma|mesh-gradient|grain"
#define GLYPHS    "none|dot|glow|ring|streak|spark|shard"

/* The five particle sections share their keys */
#define PARTICLES(section, what) \
	{ section ".glyph", CHO, 0, 0, GLYPHS, "Shape of the particles " what ", or none." }, \
	{ section ".color", COL, 0, 0, NULL, "Their colour." }, \
	{ section ".count", NUM, 0, 200, NULL, "How many, at the effects level `full`; lower levels use fewer." }, \
	{ section ".size", NUM, 0.2, 40, NULL, "Largest radius; the smallest is a third of it." }, \
	{ section ".speed", NUM, 0, 1200, NULL, "Fastest start, in units a second." }, \
	{ section ".life", NUM, 0.1, 60, NULL, "Longest life in seconds." }, \
	{ section ".direction", NUM, -360, 360, NULL, "Where they head in degrees: 0 right, 90 down, -90 up." }, \
	{ section ".spread", NUM, 0, 360, NULL, "How far around that direction, in degrees." }, \
	{ section ".gravity", NUM, -1200, 1200, NULL, "Pull downwards (negative: they rise), units a second squared." }

typedef struct
{
	const gchar         *name;
	LatticeSceneKeyType  type;
	gdouble              min;
	gdouble              max;
	const gchar         *choices;
	const gchar         *description;
} SceneKey;

static const SceneKey keys[] = {
	{ "background.effect", EFF, 0, 0, EFFECTS, "What fills the window: an effect's name, or the name of a .glsl file "
	  "beside the scene." },
	{ "background.color1", COL, 0, 0, NULL, "First colour of the effect: usually the ground." },
	{ "background.color2", COL, 0, 0, NULL, "Second colour." },
	{ "background.color3", COL, 0, 0, NULL, "Third colour." },
	{ "background.intensity", NUM, 0, 2, NULL, "Strength of the effect." },
	{ "background.speed", NUM, 0, 5, NULL, "How fast it moves; 0 stands still." },
	{ "background.scale", NUM, 0.1, 10, NULL, "Size of the pattern." },
	{ "background.dim", NUM, 0, 1, NULL, "Darkens (or in a light theme lightens) the effect towards the ground." },

	{ "panel.material", CHO, 0, 0, "glass|frosted|tinted|solid", "What panels are made of: glass bends and blurs the "
	  "background, frosted only blurs it, tinted and solid do neither." },
	{ "panel.opacity", NUM, 0, 1, NULL, "How much the panel's own colour covers. Text needs a calm ground." },
	{ "panel.blur", NUM, 0, 64, NULL, "Blur behind the panel." },
	{ "panel.refraction", NUM, 0, 40, NULL, "How far the rim bends what is behind it (glass)." },
	{ "panel.rim", NUM, 0, 1, NULL, "Light along the rim (glass)." },
	{ "panel.dispersion", NUM, 0, 1, NULL, "Rainbow edge of the rim (glass)." },
	{ "panel.radius", NUM, 0, 40, NULL, "Corner radius of panels." },
	{ "panel.gap", NUM, 0, 40, NULL, "Room between panels." },
	{ "panel.border", COL, 0, 0, NULL, "Colour of the outline." },
	{ "panel.border-width", NUM, 0, 6, NULL, "Width of the outline." },
	{ "panel.border-opacity", NUM, 0, 1, NULL, "Opacity of the outline." },
	{ "panel.glow", NUM, 0, 40, NULL, "Glow around panels." },
	{ "panel.brackets", NUM, 0, 40, NULL, "Length of bright corner brackets, 0 for none." },

	{ "accent.color", COL, 0, 0, NULL, "Colour of selection, focus and buttons." },
	{ "accent.glow", NUM, 0, 40, NULL, "Glow around what is selected or focused." },
	{ "accent.radius", NUM, 0, 40, NULL, "Corner radius of rows, bubbles and buttons." },

	{ "motion.response", NUM, 0, 2, NULL, "Seconds a panel or row takes to settle; 0 jumps." },
	{ "motion.damping", NUM, 0.2, 2, NULL, "Below 1 it overshoots, 1 just settles." },
	{ "motion.parallax", NUM, 0, 40, NULL, "How far the background follows the pointer." },

	{ "bloom.threshold", NUM, 0, 1, NULL, "Brightness above which the background glows. Text never blooms." },
	{ "bloom.intensity", NUM, 0, 2, NULL, "Strength of that glow; 0 turns it off." },

	PARTICLES("ambient", "always drifting in the background"),
	PARTICLES("send", "when you send a message"),
	PARTICLES("receive", "when a message arrives in the open room"),
	PARTICLES("react", "when a reaction appears"),
	PARTICLES("mention", "when somebody mentions you")
};

struct _LatticeScene
{
	GObject       parent_instance;

	gchar        *nick;
	gchar        *label;
	gboolean      user;
	LatticeScene *parent;
	GHashTable   *values;    /* key -> text, checked */
	GHashTable   *shaders;   /* key -> source */
	GPtrArray    *warnings;
};

G_DEFINE_FINAL_TYPE(LatticeScene, lattice_scene, G_TYPE_OBJECT)

GType
lattice_scene_key_type_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ LATTICE_SCENE_KEY_NUMBER, "LATTICE_SCENE_KEY_NUMBER", "number" },
			{ LATTICE_SCENE_KEY_CHOICE, "LATTICE_SCENE_KEY_CHOICE", "choice" },
			{ LATTICE_SCENE_KEY_COLOR, "LATTICE_SCENE_KEY_COLOR", "color" },
			{ LATTICE_SCENE_KEY_EFFECT, "LATTICE_SCENE_KEY_EFFECT", "effect" },
			{ 0, NULL, NULL }
		};
		GType id = g_enum_register_static(g_intern_static_string("LatticeSceneKeyType"), values);

		g_once_init_leave(&type, id);
	}
	return type;
}

static void
lattice_scene_finalize(
	GObject *object
){
	LatticeScene *self = LATTICE_SCENE(object);

	g_clear_pointer(&self->nick, g_free);
	g_clear_pointer(&self->label, g_free);
	g_clear_object(&self->parent);
	g_clear_pointer(&self->values, g_hash_table_unref);
	g_clear_pointer(&self->shaders, g_hash_table_unref);
	g_clear_pointer(&self->warnings, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_scene_parent_class)->finalize(object);
}

static void
lattice_scene_class_init(
	LatticeSceneClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_scene_finalize;
}

static void
lattice_scene_init(
	LatticeScene *self
){
	self->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->shaders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
}

/* ── the key table ────────────────────────────────────────────────────── */

static const SceneKey *
find_key(
	const gchar *name
){
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(keys); i++)
		if (strcmp(keys[i].name, name) == 0)
			return &keys[i];
	return NULL;
}

/* Whether @word is one of @choices ("a|b|c"). */
static gboolean
is_choice(
	const gchar *choices,
	const gchar *word
){
	g_auto(GStrv) all = g_strsplit(choices, "|", -1);

	return g_strv_contains((const gchar * const *)all, word);
}

/* A colour: `#rrggbb`, or a name as themes write them. */
static gboolean
is_color(
	const gchar *text
){
	gsize i;

	if (text[0] == '#')
	{
		for (i = 1; text[i] != '\0'; i++)
			if (!g_ascii_isxdigit(text[i]))
				return FALSE;
		return i == 7;
	}
	for (i = 0; text[i] != '\0'; i++)
		if (!g_ascii_islower(text[i]) && !g_ascii_isdigit(text[i]) && text[i] != '_')
			return FALSE;
	return i > 0 && i <= 64;
}

/**
 * lattice_scene_get_n_keys:
 *
 * Returns: how many keys a scene file may set
 */
guint
lattice_scene_get_n_keys(void)
{
	return G_N_ELEMENTS(keys);
}

/**
 * lattice_scene_get_key:
 * @index: a number below lattice_scene_get_n_keys()
 * @type: (out) (optional): what the key holds
 * @min: (out) (optional): smallest number
 * @max: (out) (optional): largest number
 * @choices: (out) (optional) (nullable) (transfer none): the words allowed,
 *   separated by `|`
 * @description: (out) (optional) (transfer none): what the key does
 *
 * Describes one key, for documentation and editors.
 *
 * Returns: (transfer none) (nullable): the key, `section.name`
 */
const gchar *
lattice_scene_get_key(
	guint                 index,
	LatticeSceneKeyType  *type,
	gdouble              *min,
	gdouble              *max,
	const gchar         **choices,
	const gchar         **description
){
	g_return_val_if_fail(index < G_N_ELEMENTS(keys), NULL);

	if (type != NULL)
		*type = keys[index].type;
	if (min != NULL)
		*min = keys[index].min;
	if (max != NULL)
		*max = keys[index].max;
	if (choices != NULL)
		*choices = keys[index].choices;
	if (description != NULL)
		*description = keys[index].description;
	return keys[index].name;
}

/* ── reading ──────────────────────────────────────────────────────────── */

static void
warn(
	LatticeScene *self,
	const gchar  *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
warn(
	LatticeScene *self,
	const gchar  *format,
	...
){
	va_list args;

	va_start(args, format);
	g_ptr_array_add(self->warnings, g_strdup_vprintf(format, args));
	va_end(args);
}

/*
 * read_shader:
 *
 * The text of a `.glsl` file beside the scene.  The path may not leave
 * @directory, not even through a symbolic link.
 */
static gchar *
read_shader(
	const gchar  *directory,
	const gchar  *name,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInfo) info = NULL;
	gsize length;

	if (directory == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "a shader needs a scene that is a file");
		return NULL;
	}
	path = lattice_path_resolve_inside(directory, name, error);
	if (path == NULL)
		return NULL;

	/* the size first: a file is never read only to be refused */
	file = g_file_new_for_path(path);
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                         G_FILE_QUERY_INFO_NONE, NULL, error);
	if (info == NULL)
		return NULL;
	if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR ||
	    g_file_info_get_size(info) > LATTICE_SCENE_MAX_SHADER_SIZE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "%s is not a file of at most %d KiB", name,
		            LATTICE_SCENE_MAX_SHADER_SIZE / 1024);
		return NULL;
	}
	if (!g_file_get_contents(path, &text, &length, error))
		return NULL;
	if (memchr(text, '\0', length) != NULL || !g_utf8_validate(text, (gssize)length, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "%s is not text", name);
		return NULL;
	}
	return g_steal_pointer(&text);
}

/* Checks one value and keeps it; a bad one is a warning. */
static void
take_value(
	LatticeScene *self,
	const gchar  *name,
	const gchar  *text,
	const gchar  *directory
){
	const SceneKey *key = find_key(name);

	if (key == NULL)
	{
		warn(self, "unknown key \"%s\"", name);
		return;
	}
	if (text == NULL)
	{
		warn(self, "%s must be a single value", name);
		return;
	}
	switch (key->type)
	{
	case LATTICE_SCENE_KEY_NUMBER:
	{
		gchar *end = NULL;
		gdouble v = g_ascii_strtod(text, &end);

		if (end == text || *end != '\0' || !(v >= key->min && v <= key->max))
		{
			warn(self, "%s: \"%s\" is not a number from %g to %g", name, text, key->min, key->max);
			return;
		}
		break;
	}
	case LATTICE_SCENE_KEY_CHOICE:
		if (!is_choice(key->choices, text))
		{
			warn(self, "%s: \"%s\" is not one of %s", name, text, key->choices);
			return;
		}
		break;
	case LATTICE_SCENE_KEY_COLOR:
		if (!is_color(text))
		{
			warn(self, "%s: \"%s\" is neither a theme colour's name nor #rrggbb", name, text);
			return;
		}
		break;
	case LATTICE_SCENE_KEY_EFFECT:
		if (g_str_has_suffix(text, ".glsl"))
		{
			g_autoptr(GError) error = NULL;
			gchar *source = read_shader(directory, text, &error);

			if (source == NULL)
			{
				warn(self, "%s: %s", name, error->message);
				return;
			}
			g_hash_table_replace(self->shaders, g_strdup(name), source);
		}
		else if (!is_choice(key->choices, text))
		{
			warn(self, "%s: \"%s\" is neither a .glsl file nor one of %s", name, text, key->choices);
			return;
		}
		break;
	default:
		return;
	}
	g_hash_table_replace(self->values, g_strdup(name), g_strdup(text));
}

/* A name fit for a menu: one line of at most 64 characters. */
static gchar *
one_line(
	const gchar *text
){
	g_autofree gchar *valid = g_utf8_make_valid(text, -1);
	GString *out = g_string_new(NULL);
	const gchar *p;
	guint n = 0;

	for (p = valid; *p != '\0' && n < 64; p = g_utf8_next_char(p), n++)
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isprint(c))
			g_string_append_unichar(out, c);
	}
	return g_strstrip(g_string_free(out, FALSE));
}

/* A scalar's text, else NULL. */
static const gchar *
scalar_text(
	YamlNode *node
){
	return node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR ? yaml_node_get_scalar(node) : NULL;
}

/* The root mapping of a scene file, kept by @parser. */
static YamlMapping *
parse(
	YamlParser   *parser,
	const gchar  *yaml,
	gssize        length,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	gsize len = length < 0 ? strlen(yaml) : (gsize)length;

	if (len > LATTICE_SCENE_MAX_SIZE || memchr(yaml, '\0', len) != NULL ||
	    !g_utf8_validate(yaml, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "a scene is UTF-8 text of at most %d KiB",
		            LATTICE_SCENE_MAX_SIZE / 1024);
		return NULL;
	}
	if (!yaml_parser_load_from_data(parser, yaml, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "%s", local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "a scene is a mapping of sections");
		return NULL;
	}
	return yaml_node_get_mapping(root);
}

/**
 * lattice_scene_new_from_yaml:
 * @nick: the scene's nick (its file name without `.yaml`)
 * @yaml: the text of the file
 * @length: its length in bytes, or -1 when it ends in a NUL
 * @parent: (nullable): the scene giving what @yaml leaves out
 * @directory: (nullable): where `.glsl` files are looked for; %NULL allows
 *   none.  With one, this reads them: call it off the main loop
 * @error: return location for a #GError
 *
 * Reads a scene.  Unknown keys and wrong values are warnings
 * (lattice_scene_get_warnings()) and @parent's value counts; only text that
 * is no scene at all fails, with %LATTICE_ERROR_THEME.
 *
 * Returns: (transfer full) (nullable): the scene
 */
LatticeScene *
lattice_scene_new_from_yaml(
	const gchar   *nick,
	const gchar   *yaml,
	gssize         length,
	LatticeScene  *parent,
	const gchar   *directory,
	GError       **error
){
	g_autoptr(LatticeScene) self = NULL;
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlMapping *map;
	guint i;
	guint k;

	g_return_val_if_fail(nick != NULL && yaml != NULL, NULL);
	g_return_val_if_fail(parent == NULL || LATTICE_IS_SCENE(parent), NULL);

	map = parse(parser, yaml, length, error);
	if (map == NULL)
		return NULL;
	self = g_object_new(LATTICE_TYPE_SCENE, NULL);
	self->nick = g_strdup(nick);
	self->label = g_strdup(nick);
	self->parent = parent != NULL ? g_object_ref(parent) : NULL;

	for (i = 0; i < yaml_mapping_get_size(map); i++)
	{
		const gchar *section = yaml_mapping_get_key(map, i);
		YamlNode *node = section != NULL ? yaml_mapping_get_member(map, section) : NULL;
		YamlMapping *inner;

		if (section == NULL || strcmp(section, "extends") == 0)
			continue;
		if (strcmp(section, "name") == 0)
		{
			const gchar *text = scalar_text(node);
			g_autofree gchar *line = text != NULL ? one_line(text) : NULL;

			if (line == NULL || *line == '\0')
				warn(self, "name must be a line of text");
			else
			{
				g_free(self->label);
				self->label = g_steal_pointer(&line);
			}
			continue;
		}
		if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		{
			warn(self, "\"%s\" is not a section", section);
			continue;
		}
		inner = yaml_node_get_mapping(node);
		for (k = 0; k < yaml_mapping_get_size(inner); k++)
		{
			const gchar *key = yaml_mapping_get_key(inner, k);
			g_autofree gchar *full = NULL;

			if (key == NULL)
				continue;
			full = g_strconcat(section, ".", key, NULL);
			take_value(self, full, scalar_text(yaml_mapping_get_member(inner, key)), directory);
		}
	}
	return g_steal_pointer(&self);
}

/* ── finding scenes ───────────────────────────────────────────────────── */

/* A scene file read but not resolved yet. */
typedef struct
{
	gchar    *nick;
	gchar    *text;
	gsize     length;
	gchar    *directory;   /* NULL for a shipped scene */
	gboolean  busy;        /* being resolved: meeting it again is a loop */
	gboolean  failed;
	LatticeScene *scene;
} Source;

static void
source_free(
	gpointer data
){
	Source *s = data;

	g_free(s->nick);
	g_free(s->text);
	g_free(s->directory);
	g_clear_object(&s->scene);
	g_free(s);
}

static Source *
find_source(
	GPtrArray   *sources,
	const gchar *nick
){
	guint i;

	for (i = 0; i < sources->len; i++)
	{
		Source *s = g_ptr_array_index(sources, i);

		if (g_strcmp0(s->nick, nick) == 0)
			return s;
	}
	return NULL;
}

/*
 * resolve:
 *
 * Reads @s after the scene it extends.  A parent that is missing, broken
 * or extends its way back here is replaced by the default scene, with a
 * warning on the scene that asked for it.
 */
static LatticeScene *
resolve(
	GPtrArray *sources,
	Source    *s,
	guint      depth
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *extends = NULL;
	g_autofree gchar *complaint = NULL;
	LatticeScene *parent = NULL;
	YamlMapping *map;
	gboolean is_default = strcmp(s->nick, LATTICE_SCENE_DEFAULT) == 0 && s->directory == NULL;

	if (s->scene != NULL || s->failed)
		return s->scene;
	s->busy = TRUE;
	parser = yaml_parser_new();
	map = parse(parser, s->text, (gssize)s->length, &error);
	if (map != NULL && !is_default)
	{
		YamlNode *node = yaml_mapping_get_member(map, "extends");
		const gchar *text = scalar_text(node);
		Source *from;

		if (node != NULL && text == NULL)
			complaint = g_strdup("extends must be a scene's name");
		extends = g_strdup(text != NULL ? text : LATTICE_SCENE_DEFAULT);
		from = find_source(sources, extends);
		if (from == NULL)
			complaint = g_strdup_printf("extends: there is no scene \"%s\"", extends);
		else if (from->busy || depth >= MAX_DEPTH)
			complaint = g_strdup_printf("extends: \"%s\" leads back here or too far", extends);
		else
			parent = resolve(sources, from, depth + 1);
		if (parent == NULL && complaint == NULL)
			complaint = g_strdup_printf("extends: \"%s\" cannot be read", extends);
		if (parent == NULL)
		{
			from = find_source(sources, LATTICE_SCENE_DEFAULT);
			parent = from != NULL && !from->busy ? resolve(sources, from, 0) : NULL;
		}
	}
	if (map != NULL)
		s->scene = lattice_scene_new_from_yaml(s->nick, s->text, (gssize)s->length, parent, s->directory, &error);
	if (s->scene != NULL)
	{
		s->scene->user = s->directory != NULL;
		if (complaint != NULL)
			warn(s->scene, "%s", complaint);
	}
	else
	{
		s->failed = TRUE;
		g_warning("scene %s: %s", s->nick, error->message);
	}
	s->busy = FALSE;
	return s->scene;
}

/* Reads the user's scene files, sorted by name. */
static void
add_user_sources(
	GPtrArray   *sources,
	const gchar *directory
){
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const gchar *name;
	guint i;

	if (dir == NULL)
		return;
	while ((name = g_dir_read_name(dir)) != NULL)
		if (name[0] != '.' && g_str_has_suffix(name, ".yaml") && g_utf8_validate(name, -1, NULL))
			g_ptr_array_add(names, g_strdup(name));
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	for (i = 0; i < names->len; i++)
	{
		g_autofree gchar *path = g_build_filename(directory, g_ptr_array_index(names, i), NULL);
		g_autofree gchar *nick = g_strndup(g_ptr_array_index(names, i),
		                                   strlen(g_ptr_array_index(names, i)) - strlen(".yaml"));
		g_autoptr(GFile) file = g_file_new_for_path(path);
		g_autoptr(GFileInfo) info = NULL;
		g_autoptr(GError) error = NULL;
		Source *s;

		/* a shipped scene keeps its name: extend it under another one */
		if (find_source(sources, nick) != NULL)
		{
			g_warning("scene %s: the name belongs to a scene of lattice's; rename the file", nick);
			continue;
		}
		info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
		                         G_FILE_QUERY_INFO_NONE, NULL, NULL);
		if (info == NULL || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR ||
		    g_file_info_get_size(info) > LATTICE_SCENE_MAX_SIZE)
		{
			g_warning("scene %s: not a file of at most %d KiB", nick, LATTICE_SCENE_MAX_SIZE / 1024);
			continue;
		}
		s = g_new0(Source, 1);
		s->nick = g_steal_pointer(&nick);
		s->directory = g_strdup(directory);
		if (!g_file_get_contents(path, &s->text, &s->length, &error))
		{
			g_warning("scene %s: %s", s->nick, error->message);
			source_free(s);
			continue;
		}
		g_ptr_array_add(sources, s);
	}
}

/**
 * lattice_scene_get_user_dir:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/lattice/scenes`
 */
gchar *
lattice_scene_get_user_dir(void)
{
	return g_build_filename(g_get_user_config_dir(), "lattice", "scenes", NULL);
}

/**
 * lattice_scene_get_builtin_yaml:
 * @nick: a scene's nick
 *
 * The commented file of a scene lattice ships (data/scenes/), to start a
 * scene of one's own from.
 *
 * Returns: (transfer none) (nullable): its text, or %NULL for another nick
 */
const gchar *
lattice_scene_get_builtin_yaml(
	const gchar *nick
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lattice_builtin_scenes); i++)
		if (g_strcmp0(lattice_builtin_scenes[i].nick, nick) == 0)
			return lattice_builtin_scenes[i].yaml;
	return NULL;
}

/**
 * lattice_scene_list:
 * @user_dir: (nullable): the user's scenes, or %NULL for
 *   lattice_scene_get_user_dir()
 *
 * The shipped scenes (the default first), then the user's by name.  This
 * reads files: a frontend uses lattice_scene_list_async(); this form is for
 * command-line tools and tests.  Files that are no scene are skipped with a
 * warning.
 *
 * Returns: (transfer full): a #GListModel of #LatticeScene
 */
GListModel *
lattice_scene_list(
	const gchar *user_dir
){
	g_autoptr(GPtrArray) sources = g_ptr_array_new_with_free_func(source_free);
	g_autofree gchar *directory = user_dir != NULL ? g_strdup(user_dir) : lattice_scene_get_user_dir();
	GListStore *store = g_list_store_new(LATTICE_TYPE_SCENE);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lattice_builtin_scenes); i++)
	{
		Source *s = g_new0(Source, 1);

		s->nick = g_strdup(lattice_builtin_scenes[i].nick);
		s->text = g_strdup(lattice_builtin_scenes[i].yaml);
		s->length = strlen(s->text);
		g_ptr_array_add(sources, s);
	}
	add_user_sources(sources, directory);
	for (i = 0; i < sources->len; i++)
	{
		LatticeScene *scene = resolve(sources, g_ptr_array_index(sources, i), 0);

		if (scene != NULL)
			g_list_store_append(store, scene);
	}
	return G_LIST_MODEL(store);
}

static void
list_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	g_task_return_pointer(task, lattice_scene_list(data), g_object_unref);
}

/**
 * lattice_scene_list_async:
 * @user_dir: (nullable): the user's scenes, or %NULL for
 *   lattice_scene_get_user_dir()
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: user data for @callback
 *
 * lattice_scene_list() on a worker thread.
 */
void
lattice_scene_list_async(
	const gchar         *user_dir,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);

	g_task_set_task_data(task, g_strdup(user_dir), g_free);
	g_task_run_in_thread(task, list_thread);
}

/**
 * lattice_scene_list_finish:
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of #LatticeScene, or
 *   %NULL when cancelled
 */
GListModel *
lattice_scene_list_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_scene_find:
 * @scenes: a #GListModel of #LatticeScene
 * @nick: (nullable): the scene wanted (`lrg.scene`)
 *
 * Returns: (transfer full) (nullable): that scene; the first one, which is
 *   the default, when there is no such scene; %NULL only for an empty list
 */
LatticeScene *
lattice_scene_find(
	GListModel  *scenes,
	const gchar *nick
){
	guint i;

	g_return_val_if_fail(G_IS_LIST_MODEL(scenes), NULL);
	for (i = 0; i < g_list_model_get_n_items(scenes); i++)
	{
		g_autoptr(LatticeScene) s = g_list_model_get_item(scenes, i);

		if (g_strcmp0(s->nick, nick) == 0)
			return g_steal_pointer(&s);
	}
	return g_list_model_get_item(scenes, 0);
}

/* ── one scene ────────────────────────────────────────────────────────── */

/**
 * lattice_scene_get_nick:
 * @self: a #LatticeScene
 *
 * Returns: (transfer none): the nick, as `lrg.scene` names it
 */
const gchar *
lattice_scene_get_nick(
	LatticeScene *self
){
	g_return_val_if_fail(LATTICE_IS_SCENE(self), NULL);
	return self->nick;
}

/**
 * lattice_scene_get_label:
 * @self: a #LatticeScene
 *
 * Returns: (transfer none): the name to show
 */
const gchar *
lattice_scene_get_label(
	LatticeScene *self
){
	g_return_val_if_fail(LATTICE_IS_SCENE(self), NULL);
	return self->label;
}

/**
 * lattice_scene_is_user_scene:
 * @self: a #LatticeScene
 *
 * Returns: whether it came from the user's folder
 */
gboolean
lattice_scene_is_user_scene(
	LatticeScene *self
){
	g_return_val_if_fail(LATTICE_IS_SCENE(self), FALSE);
	return self->user;
}

/**
 * lattice_scene_get_warnings:
 * @self: a #LatticeScene
 *
 * Returns: (transfer full) (array zero-terminated=1): what was wrong in the
 *   file, one line each
 */
GStrv
lattice_scene_get_warnings(
	LatticeScene *self
){
	GStrv out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_SCENE(self), NULL);
	out = g_new0(gchar *, self->warnings->len + 1);
	for (i = 0; i < self->warnings->len; i++)
		out[i] = g_strdup(g_ptr_array_index(self->warnings, i));
	return out;
}

/**
 * lattice_scene_is_set:
 * @self: a #LatticeScene
 * @key: a key, `section.name`
 *
 * Returns: whether this scene's own file sets @key
 */
gboolean
lattice_scene_is_set(
	LatticeScene *self,
	const gchar  *key
){
	g_return_val_if_fail(LATTICE_IS_SCENE(self) && key != NULL, FALSE);
	return g_hash_table_contains(self->values, key);
}

/**
 * lattice_scene_get_text:
 * @self: a #LatticeScene
 * @key: a key, `section.name`
 *
 * Returns: (transfer none) (nullable): the value as written, from the scene
 *   or the ones it extends
 */
const gchar *
lattice_scene_get_text(
	LatticeScene *self,
	const gchar  *key
){
	LatticeScene *s;

	g_return_val_if_fail(LATTICE_IS_SCENE(self), NULL);
	g_return_val_if_fail(find_key(key) != NULL, NULL);
	for (s = self; s != NULL; s = s->parent)
	{
		const gchar *v = g_hash_table_lookup(s->values, key);

		if (v != NULL)
			return v;
	}
	return NULL;
}

/**
 * lattice_scene_get_number:
 * @self: a #LatticeScene
 * @key: a key holding a number
 *
 * Returns: the number, within its limits; the smallest when nothing sets it
 */
gdouble
lattice_scene_get_number(
	LatticeScene *self,
	const gchar  *key
){
	const SceneKey *k = find_key(key);
	const gchar *text;

	g_return_val_if_fail(LATTICE_IS_SCENE(self), 0.0);
	g_return_val_if_fail(k != NULL && k->type == LATTICE_SCENE_KEY_NUMBER, 0.0);
	text = lattice_scene_get_text(self, key);
	return text != NULL ? g_ascii_strtod(text, NULL) : k->min;
}

/**
 * lattice_scene_get_shader:
 * @self: a #LatticeScene
 * @key: a key holding an effect
 *
 * Returns: (transfer none) (nullable): the source of the `.glsl` file the
 *   key names, or %NULL when it names an effect
 */
const gchar *
lattice_scene_get_shader(
	LatticeScene *self,
	const gchar  *key
){
	LatticeScene *s;

	g_return_val_if_fail(LATTICE_IS_SCENE(self), NULL);
	g_return_val_if_fail(find_key(key) != NULL, NULL);

	/* only the scene whose value counts: a child that names an effect
	 * again must not draw its parent's shader */
	for (s = self; s != NULL; s = s->parent)
		if (g_hash_table_contains(s->values, key))
			return g_hash_table_lookup(s->shaders, key);
	return NULL;
}

/**
 * lattice_scene_get_rgb:
 * @self: a #LatticeScene
 * @key: a key holding a colour
 * @theme: the theme giving named colours
 * @red: (out): red component
 * @green: (out): green component
 * @blue: (out): blue component
 *
 * A colour as it is painted.  A name the theme does not define becomes its
 * accent colour, then its text colour.
 *
 * Returns: %FALSE when nothing gives a colour; the components are then grey
 */
gboolean
lattice_scene_get_rgb(
	LatticeScene *self,
	const gchar  *key,
	LatticeTheme *theme,
	guint8       *red,
	guint8       *green,
	guint8       *blue
){
	const gchar *text;

	g_return_val_if_fail(LATTICE_IS_SCENE(self) && LATTICE_IS_THEME(theme), FALSE);
	g_return_val_if_fail(red != NULL && green != NULL && blue != NULL, FALSE);
	*red = *green = *blue = 0x80;
	text = lattice_scene_get_text(self, key);
	if (text == NULL)
		return FALSE;
	if (text[0] == '#')
	{
		guint32 v = (guint32)g_ascii_strtoull(text + 1, NULL, 16);

		*red = (guint8)((v >> 16) & 0xff);
		*green = (guint8)((v >> 8) & 0xff);
		*blue = (guint8)(v & 0xff);
		return TRUE;
	}
	return lattice_theme_get_rgb(theme, text, red, green, blue) ||
	       lattice_theme_get_rgb(theme, "accent_color", red, green, blue) ||
	       lattice_theme_get_rgb(theme, "window_fg_color", red, green, blue);
}
