/* lattice-config-search.c - finding an option by what people call it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The settings are searched by the option's title, its key, its choices and
 * its documentation, and by the table of other names below: who looks for
 * "online status" or "dark mode" does not know that lattice says presence
 * and theme.  The table is the only thing to extend; test-config-schema
 * checks that it names options that exist.
 */

#include "lattice-config-search.h"
#include "lattice-config-schema.h"
#include "lattice-config-private.h"

#include <string.h>

/* what a word of the query is worth, by where it was found */
#define WORTH_TITLE   (100)
#define WORTH_ALIAS   (90)
#define WORTH_KEY     (60)
#define WORTH_SECTION (40)
#define WORTH_CHOICE  (35)
#define WORTH_DOC     (10)
/* the start of a word only: "notif" */
#define WORTH_PREFIX(worth) ((worth) * 4 / 5)
/* the whole query is a name of it */
#define WORTH_NAME    (200)

#define QUERY_MAX     (256)

/* Other names, separated by `|`.  A section's are those of all its options. */
static const struct
{
	const gchar *key;
	const gchar *names;
} aliases[] = {
	{ "ui", "interface|appearance|look|display" },
	{ "ui.backend", "frontend|terminal version|browser version" },
	{ "ui.theme", "dark mode|light mode|night mode|colour|color|colors|colours|skin|appearance|black|white" },
	{ "ui.font", "text size|font size|bigger text|larger text|typeface|letters|tiny text" },
	{ "ui.monospace_font", "code font|fixed width font|programming font|terminal font" },
	{ "ui.code_style", "code blocks|snippets|inline code" },
	{ "ui.corporate_code_style", "slack|code blocks|inline code" },
	{ "ui.chat_width", "message width|column width|wide" },
	{ "ui.zoom", "scale|scaling|bigger|larger|smaller|magnify|text size|size|ui scale|dpi|tiny" },
	{ "ui.keymap", "keyboard shortcuts|shortcuts|hotkeys|key bindings|keybindings|keys|vim|emacs|vi mode" },
	{ "ui.tab_width", "indentation|tabs" },
	{ "ui.window_buttons", "close button|minimize|maximize|title bar|titlebar|window controls|decorations" },
	{ "ui.tile_layout", "split view|splits|panes|side by side|tiling" },
	{ "ui.chat_fill", "message width|margins|full width|wide" },
	{ "ui.sidebar_width", "room list width|channel list|left bar|left panel" },
	{ "ui.message_spacing", "padding|gap|line spacing|density|space between messages" },
	{ "ui.compact", "density|dense|irc style|small rows|condensed" },
	{ "ui.show_avatars", "profile pictures|profile photos|pfp|icons|user pictures" },
	{ "ui.time_format", "clock|24 hour|12 hour|am pm|timestamps|military time" },
	{ "ui.show_read_receipts", "seen|seen by|who read|read markers|blue ticks" },
	{ "ui.show_typing", "typing indicator|is typing|who is typing" },
	{ "ui.show_hidden_events", "debug events|state events|developer" },
	{ "ui.thread_replies_in_timeline", "threads|thread replies" },
	{ "ui.animations", "motion|reduce motion|reduced motion|effects|transitions" },
	{ "ui.scroll_speed", "mouse wheel|scrolling|scroll" },
	{ "ui.gif_autoplay", "animated images|gifs|play gifs|animation|animated" },
	{ "ui.start_page", "home page|startup|dashboard|opening screen|home screen" },
	{ "ui.tray", "system tray|menu bar|taskbar icon|notification area|background|status icon" },
	{ "ui.close_to_tray", "minimize to tray|menu bar|keep running|run in background|close button|quit" },
	{ "ui.tui", "terminal|console|command line" },
	{ "composer", "message box|typing|text box|writing|input" },
	{ "composer.send_on_enter", "enter key|return key|new line|newline|ctrl enter|shift enter" },
	{ "composer.touch_enter_sends", "enter key|on screen keyboard|phone keyboard" },
	{ "composer.markdown", "formatting|bold|italic|rich text" },
	{ "composer.syntax", "formatting|org mode" },
	{ "composer.send_later", "schedule|scheduled messages|delay|timer" },
	{ "composer.emoji_completion", "emojis|smileys|emoji suggestions|autocomplete|shortcodes|emoticons" },
	{ "composer.spellcheck", "spelling|spell check|autocorrect|dictionary|red underline" },
	{ "composer.editor", "external editor|text editor" },
	{ "notifications", "alerts|pings|popups" },
	{ "notifications.enabled", "turn off notifications|mute|mute all|do not disturb|dnd|silence|quiet" },
	{ "notifications.show_content", "message preview|preview|lock screen|show text" },
	{ "notifications.sound", "noise|beep|ding|chime|mute|audio|silent" },
	{ "notifications.mentions_only", "only when mentioned|pings only|highlights|at me" },
	{ "notifications.muted_rooms", "mute room|mute chat|mute channel|silence room" },
	{ "notifications.muted_spaces", "mute space|mute server|mute community|silence space" },
	{ "matrix", "network|connection|server|homeserver" },
	{ "matrix.sync_mode", "sliding sync|refresh" },
	{ "matrix.sync_timeout", "long poll|refresh interval" },
	{ "matrix.request_timeout", "slow connection|time out" },
	{ "matrix.max_retries", "retry|reconnect" },
	{ "matrix.proxy", "tor|socks|vpn|http proxy" },
	{ "security", "privacy|safety|encryption" },
	{ "security.share_keys_with", "who can read|encryption keys|e2ee|decrypt" },
	{ "security.accept_forwarded_keys", "encryption keys|key sharing|unable to decrypt" },
	{ "security.warn_unverified_devices", "warning|unverified sessions|send anyway|shield" },
	{ "security.verify_unencrypted", "emoji verification|verify|verification|element x" },
	{ "security.verify_unencrypted_users", "emoji verification|verify|verification|trusted people" },
	{ "security.key_backup", "message backup|save keys|recovery|old messages|history" },
	{ "security.key_backup_auto_restore", "message backup|old messages|recovery|history|unable to decrypt" },
	{ "security.send_presence", "online status|status|appear offline|invisible|away|idle|last seen|active status|"
	                            "show me as online|offline" },
	{ "security.show_presence", "online status|status|who is online|green dot|away|idle|last seen|offline" },
	{ "security.dehydrated_device", "offline messages|receive while signed out|signed out" },
	{ "security.secret_backend", "keyring|password store|keychain|passphrase|credential manager|wallet" },
	{ "security.send_read_receipts", "seen|read status|blue ticks|let others know i read|hide that i read" },
	{ "security.send_typing", "typing indicator|is typing|hide typing" },
	{ "security.url_previews", "link previews|link preview|embeds|unfurl|website cards|thumbnails" },
	{ "security.app_lock", "pin|password|passcode|screen lock|lock screen|lock app" },
	{ "security.app_lock_timeout", "auto lock|lock after|idle time|inactivity" },
	{ "media", "pictures|images|photos|files|videos" },
	{ "media.auto_download_max_mb", "automatic downloads|save data|data usage|bandwidth|file size" },
	{ "media.hidden_rooms", "hide pictures|hide images|nsfw|blur|safe mode" },
	{ "media.cache_max_mb", "disk space|storage|clear cache|disk usage" },
	{ "media.strip_metadata", "exif|gps|location|remove metadata|geotag" },
	{ "media.compress_images", "resize|image quality|smaller pictures|original quality" },
	{ "media.video", "youtube|movies|player" },
	{ "media.video.embeds", "video links|inline videos|show videos" },
	{ "media.video.open", "picture in picture|pop out|popout|pip" },
	{ "media.video.load", "autoplay|auto play|autoload" },
	{ "media.video.thumbnails", "video preview|still" },
	{ "media.video.quality", "resolution|hd|1080|720" },
	{ "media.video.volume", "loudness|sound|audio" },
	{ "media.video.external_player", "vlc|mpv|open in player" },
	{ "keys", "keyboard shortcuts|shortcuts|hotkeys|keymap" },
	{ "keys.bindings", "keyboard shortcuts|custom shortcuts|hotkeys|remap|rebind|key bindings|keybindings|keymap" },
	{ "search", "find|history" },
	{ "search.index_encrypted", "search encrypted messages|private search" },
	{ "search.backfill_days", "old messages|how far back|history" },
	{ "search.saved", "saved searches|smart folders|filters" },
	{ "plugins", "extensions|add ons|addons|mods|scripts|bots" },
	{ "stickers", "sticker packs|sticker pictures" },
	{ "calls", "voice|video call|phone|ringing|meeting" },
	{ "calls.default_camera_on", "webcam|video on|start with camera" },
	{ "calls.ring_timeout", "ringtone|how long it rings" },
	{ "calls.audio_device", "microphone|mic|input device|headset" },
	{ "calls.video_device", "webcam|camera" },
	{ "ai", "assistant|chatbot|llm|artificial intelligence" },
	{ "ai.enabled", "turn off ai|disable ai|summaries" },
	{ "ai.transcribe", "speech to text|voice to text|captions|dictation" },
	{ "logging", "logs|debug|troubleshooting|diagnostics" },
	{ "logging.file", "log file|bug report" },
	{ "daemon", "background service|run in background|autostart" },
	{ "web", "browser" },
};

/* Words that say nothing about what is looked for. */
static const gchar * const fillers[] = {
	"a", "an", "and", "any", "are", "can", "change", "disable", "do", "does", "enable", "find", "for", "get",
	"how", "i", "in", "is", "it", "make", "me", "my", "of", "off", "on", "option", "options", "or", "set",
	"setting", "settings", "the", "to", "turn", "want", "what", "where", "with", "you", "your", NULL
};

/**
 * lattice_config_schema_get_n_aliases:
 *
 * Returns: how many options and sections have other names
 */
guint
lattice_config_schema_get_n_aliases(void)
{
	return G_N_ELEMENTS(aliases);
}

/**
 * lattice_config_schema_get_aliases:
 * @key: an option's or a section's key
 *
 * Returns: (transfer none) (nullable): other names people have for it,
 *   separated by `|`, or %NULL
 */
const gchar *
lattice_config_schema_get_aliases(
	const gchar *key
){
	guint i;

	for (i = 0; key != NULL && i < G_N_ELEMENTS(aliases); i++)
		if (strcmp(aliases[i].key, key) == 0)
			return aliases[i].names;
	return NULL;
}

/* The words of @text, folded, with no accents where there is a plain form. */
static gchar **
words_of(
	const gchar *text
){
	g_auto(GStrv) plain = NULL;

	if (text == NULL)
		return g_new0(gchar *, 1);
	return g_str_tokenize_and_fold(text, NULL, &plain);
}

/*
 * lattice_search_words_internal:
 *
 * What a person typed, as words to look for.  "how do I change the font"
 * is "font"; a query of such words only ("on", as somebody types "online")
 * keeps them.  Empty for one without a word.
 */
gchar **
lattice_search_words_internal(
	const gchar *query
){
	g_autofree gchar *bounded = query != NULL ? g_utf8_make_valid(query, (gssize)strnlen(query, QUERY_MAX))
	                                          : g_strdup("");
	gchar **all = words_of(bounded);
	guint kept = 0;
	guint i;

	for (i = 0; all[i] != NULL; i++)
		if (!g_strv_contains(fillers, all[i]))
			kept++;
	if (kept == 0)
		return all;
	kept = 0;
	for (i = 0; all[i] != NULL; i++)
	{
		if (g_strv_contains(fillers, all[i]))
			g_free(all[i]);
		else
			all[kept++] = all[i];
	}
	all[kept] = NULL;
	return all;
}

/* @word among the words @in: its worth, less for the start of a word, or 0.  "sounds"
 * finds "sound", too. */
static guint
word_worth(
	const gchar  *word,
	gchar       **in,
	guint         worth
){
	gsize len = strlen(word);
	guint best = 0;
	guint i;

	for (i = 0; in[i] != NULL; i++)
	{
		if (strcmp(in[i], word) == 0)
			return worth;
		if (g_str_has_prefix(in[i], word) ||
		    (len > 3 && word[len - 1] == 's' && strlen(in[i]) == len - 1 && strncmp(in[i], word, len - 1) == 0))
			best = WORTH_PREFIX(worth);
	}
	return best;
}

/* Whether all of @words, in this order, are one of @names. */
static gboolean
is_name(
	gchar       **words,
	const gchar  *names
){
	g_autofree gchar *wanted = g_strjoinv(" ", words);
	g_auto(GStrv) each = g_strsplit(names != NULL ? names : "", "|", -1);
	guint i;

	for (i = 0; each[i] != NULL; i++)
	{
		g_auto(GStrv) in = words_of(each[i]);
		g_autofree gchar *name = g_strjoinv(" ", in);

		if (strcmp(name, wanted) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * lattice_search_score_internal:
 * @words: from lattice_search_words_internal()
 * @title: what it is called
 * @names: (nullable): other names, separated by `|`
 * @more: (nullable): text that says more about it
 * @found: (out): how many of @words are in any of them
 *
 * How well something goes with what was typed; 0: not at all.
 */
guint
lattice_search_score_internal(
	gchar       **words,
	const gchar  *title,
	const gchar  *names,
	const gchar  *more,
	guint        *found
){
	g_auto(GStrv) in_title = words_of(title);
	g_auto(GStrv) in_names = words_of(names);
	g_auto(GStrv) in_more = words_of(more);
	guint score = 0;
	guint i;

	*found = 0;
	for (i = 0; words[i] != NULL; i++)
	{
		guint worth = word_worth(words[i], in_title, WORTH_TITLE);

		worth = MAX(worth, word_worth(words[i], in_names, WORTH_ALIAS));
		worth = MAX(worth, word_worth(words[i], in_more, WORTH_DOC));
		if (worth > 0)
			(*found)++;
		score += worth;
	}
	if (score > 0 && (is_name(words, title) || is_name(words, names)))
		score += WORTH_NAME;
	return score;
}

/* An option's words, by where they stand. */
typedef struct
{
	gchar  *title;
	gchar **in_title;
	gchar **in_names;
	gchar **in_key;
	gchar **in_sections;
	gchar **in_choices;
	gchar **in_doc;
} OptionWords;

/*
 * option_words:
 *
 * The words of every option of the schema, in its order.  Neither ever
 * changes, so they are taken apart once: a search runs with every key
 * somebody types.
 */
static const OptionWords *
option_words(void)
{
	static gsize ready = 0;
	static OptionWords *all = NULL;

	if (g_once_init_enter(&ready))
	{
		guint n = lattice_config_schema_get_n_options();
		guint i;

		all = g_new0(OptionWords, n);
		for (i = 0; i < n; i++)
		{
			const LatticeConfigOption *option = lattice_config_schema_get_option(i);
			g_autoptr(GString) sections = g_string_new(NULL);
			const gchar *dot;

			/* every section it is in: ai.features.triage.encrypted is in three */
			for (dot = strchr(option->key, '.'); dot != NULL; dot = strchr(dot + 1, '.'))
			{
				g_autofree gchar *section = g_strndup(option->key, (gsize)(dot - option->key));
				const gchar *names = lattice_config_schema_get_aliases(section);

				g_string_append_printf(sections, "%s|", names != NULL ? names : "");
			}
			all[i].title = lattice_config_option_get_title(option);
			all[i].in_title = words_of(all[i].title);
			all[i].in_names = words_of(lattice_config_schema_get_aliases(option->key));
			all[i].in_key = words_of(option->key);
			all[i].in_sections = words_of(sections->str);
			all[i].in_choices = words_of(option->choices);
			all[i].in_doc = words_of(option->doc);
		}
		g_once_init_leave(&ready, 1);
	}
	return all;
}

/* The same for an option, with its key, choices and sections. */
static guint
option_score(
	const LatticeConfigOption  *option,
	const OptionWords          *in,
	gchar                     **words,
	guint                      *found
){
	guint score = 0;
	guint i;

	*found = 0;
	for (i = 0; words[i] != NULL; i++)
	{
		guint worth = word_worth(words[i], in->in_title, WORTH_TITLE);

		worth = MAX(worth, word_worth(words[i], in->in_names, WORTH_ALIAS));
		worth = MAX(worth, word_worth(words[i], in->in_key, WORTH_KEY));
		worth = MAX(worth, word_worth(words[i], in->in_sections, WORTH_SECTION));
		worth = MAX(worth, word_worth(words[i], in->in_choices, WORTH_CHOICE));
		worth = MAX(worth, word_worth(words[i], in->in_doc, WORTH_DOC));
		if (worth > 0)
			(*found)++;
		score += worth;
	}
	if (score > 0 && (is_name(words, in->title) || is_name(words, lattice_config_schema_get_aliases(option->key))))
		score += WORTH_NAME;
	return score;
}

typedef struct
{
	const LatticeConfigOption *option;
	guint                      index;
	guint                      found;
	guint                      score;
} Hit;

static gint
compare_hits(
	gconstpointer a,
	gconstpointer b
){
	const Hit *x = a;
	const Hit *y = b;

	if (x->score != y->score)
		return x->score > y->score ? -1 : 1;
	return x->index < y->index ? -1 : 1;
}

/**
 * lattice_config_schema_search:
 * @query: what somebody looks for, in their own words
 *
 * The options that go with @query, the best first: by title, by the other
 * names people have for them ("dark mode" is `ui.theme`, "online status"
 * `security.send_presence`), by key, choices, section and documentation.
 * An option has to go with every word of @query that says something, or,
 * when none does, with as many as any does.  Another system's options are
 * left out.
 *
 * Returns: (transfer full) (array zero-terminated=1): the options' keys;
 *   empty for no match or an empty @query
 */
gchar **
lattice_config_schema_search(
	const gchar *query
){
	g_auto(GStrv) words = lattice_search_words_internal(query);
	g_autoptr(GArray) hits = g_array_new(FALSE, FALSE, sizeof(Hit));
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	const OptionWords *in = option_words();
	guint n = lattice_config_schema_get_n_options();
	guint most = 0;
	guint i;

	for (i = 0; words[0] != NULL && i < n; i++)
	{
		Hit hit = { lattice_config_schema_get_option(i), i, 0, 0 };

		if (hit.option->type == LATTICE_CONFIG_TYPE_SECTION || !lattice_config_option_is_for_this_system(hit.option))
			continue;
		hit.score = option_score(hit.option, &in[i], words, &hit.found);
		if (hit.score == 0)
			continue;
		most = MAX(most, hit.found);
		g_array_append_val(hits, hit);
	}
	g_array_sort(hits, compare_hits);
	for (i = 0; i < hits->len; i++)
	{
		const Hit *hit = &g_array_index(hits, Hit, i);

		if (hit->found == most)
			g_ptr_array_add(out, g_strdup(hit->option->key));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}
