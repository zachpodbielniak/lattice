/* lattice-theme.c - colour themes shared by every backend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A theme is a palette of named colours in libadwaita's `@define-color`
 * vocabulary plus a few lattice names.  The GTK backend loads the CSS as
 * is; the terminal backend reads the same named colours as RGB.  One file
 * therefore themes both frontends.  A user theme is a file in
 * ~/.config/lattice/themes/, put there by hand or by an import
 * (lattice-theme-import.c): a .json file with a name, a variant and
 * colours (lattice-theme-json.c), or a .css file whose first line may be
 * a header:
 *
 *     /\* lattice-theme: label="Gruvbox Dark" variant=dark *\/
 *
 * Only `@define-color name #rrggbb;` (or #rgb) lines are read as colours;
 * any other CSS in the file is passed to GTK untouched.  Files are capped
 * in size and never executed or followed through imports here.
 */

#include "lattice.h"
#include "util/lattice-file-private.h"
#include "theme/lattice-theme-private.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

/**
 * LatticeTheme:
 *
 * One colour theme: a nick (as used in `ui.theme`), a label, a variant and
 * the palette.
 */
struct _LatticeTheme
{
	GObject              parent_instance;

	gchar               *nick;
	gchar               *label;
	LatticeThemeVariant  variant;
	gchar               *css;
	GHashTable          *colors; /* name -> "#rrggbb" */
	gboolean             user;   /* read from the user's theme folder */
};

G_DEFINE_FINAL_TYPE(LatticeTheme, lattice_theme, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_NICK,
	PROP_LABEL,
	PROP_VARIANT,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

/*
 * Colours a complete palette defines.  User themes may be partial (GTK
 * falls back to libadwaita); built-ins are checked complete by the tests.
 */
static const gchar * const required_colors[] = {
	"window_bg_color", "window_fg_color", "view_bg_color", "view_fg_color",
	"headerbar_bg_color", "headerbar_fg_color", "sidebar_bg_color", "sidebar_fg_color",
	"card_bg_color", "card_fg_color", "popover_bg_color", "popover_fg_color",
	"dialog_bg_color", "dialog_fg_color", "accent_bg_color", "accent_fg_color",
	"accent_color", "destructive_bg_color", "destructive_color", "success_color",
	"warning_color", "error_color",
	"lattice_bubble_own_bg", "lattice_bubble_own_fg", "lattice_bubble_other_bg",
	"lattice_link", "lattice_mention_bg", "lattice_dim_fg",
	NULL
};

/*
 * A built-in palette, written as the distinct colours; the full required
 * set is derived from these (fg colours of panels match the window's).
 */
typedef struct
{
	const gchar         *nick;
	const gchar         *label;
	LatticeThemeVariant  variant;
	gboolean             emit_css; /* FALSE for "system": let libadwaita decide */
	const gchar *window_bg, *window_fg, *view_bg, *view_fg, *headerbar_bg,
	            *sidebar_bg, *card_bg, *popover_bg, *accent_bg, *accent_fg,
	            *accent, *destructive, *success, *warning, *error,
	            *own_bg, *own_fg, *other_bg, *link, *mention_bg, *dim_fg;
} Palette;

static const Palette builtin[] = {
	{ "system", "System", LATTICE_THEME_VARIANT_SYSTEM, FALSE,
	  "#242424", "#ffffff", "#1e1e1e", "#ffffff", "#303030", "#2e2e32", "#383838", "#383838",
	  "#3584e4", "#ffffff", "#78aeed", "#c01c28", "#26a269", "#cd9309", "#ff7b63",
	  "#1c71d8", "#ffffff", "#383838", "#78aeed", "#4a3d14", "#9a9a9a" },
	{ "light", "Light", LATTICE_THEME_VARIANT_LIGHT, TRUE,
	  "#fafafa", "#1e1e1e", "#ffffff", "#1e1e1e", "#ebebeb", "#ebebed", "#ffffff", "#ffffff",
	  "#3584e4", "#ffffff", "#1c71d8", "#e01b24", "#1b8553", "#9c6e03", "#c01c28",
	  "#3584e4", "#ffffff", "#ececef", "#1a5fb4", "#fbe9b7", "#6e6e6e" },
	{ "dark", "Dark", LATTICE_THEME_VARIANT_DARK, TRUE,
	  "#242424", "#ffffff", "#1e1e1e", "#ffffff", "#303030", "#2e2e32", "#383838", "#383838",
	  "#3584e4", "#ffffff", "#78aeed", "#c01c28", "#26a269", "#cd9309", "#ff7b63",
	  "#1c71d8", "#ffffff", "#383838", "#78aeed", "#4a3d14", "#9a9a9a" },
	{ "catppuccin-mocha", "Catppuccin Mocha", LATTICE_THEME_VARIANT_DARK, TRUE,
	  "#1e1e2e", "#cdd6f4", "#181825", "#cdd6f4", "#11111b", "#181825", "#313244", "#313244",
	  "#cba6f7", "#11111b", "#cba6f7", "#f38ba8", "#a6e3a1", "#f9e2af", "#f38ba8",
	  "#45475a", "#cdd6f4", "#313244", "#89b4fa", "#45405a", "#7f849c" },
	{ "catppuccin-latte", "Catppuccin Latte", LATTICE_THEME_VARIANT_LIGHT, TRUE,
	  "#eff1f5", "#4c4f69", "#e6e9ef", "#4c4f69", "#dce0e8", "#e6e9ef", "#ccd0da", "#ccd0da",
	  "#8839ef", "#eff1f5", "#8839ef", "#d20f39", "#40a02b", "#df8e1d", "#d20f39",
	  "#bcc0cc", "#4c4f69", "#ccd0da", "#1e66f5", "#f4e3c6", "#8c8fa1" },
	{ "gruvbox-dark", "Gruvbox Dark", LATTICE_THEME_VARIANT_DARK, TRUE,
	  "#282828", "#ebdbb2", "#1d2021", "#ebdbb2", "#32302f", "#1d2021", "#3c3836", "#3c3836",
	  "#d79921", "#282828", "#fabd2f", "#cc241d", "#98971a", "#d79921", "#fb4934",
	  "#504945", "#ebdbb2", "#3c3836", "#83a598", "#4d3d1a", "#a89984" },
	{ "nord", "Nord", LATTICE_THEME_VARIANT_DARK, TRUE,
	  "#2e3440", "#eceff4", "#272c36", "#eceff4", "#3b4252", "#2b303b", "#3b4252", "#3b4252",
	  "#88c0d0", "#2e3440", "#88c0d0", "#bf616a", "#a3be8c", "#ebcb8b", "#bf616a",
	  "#434c5e", "#eceff4", "#3b4252", "#81a1c1", "#4c4a3a", "#8a93a6" },
};

/*
 * Structural CSS: layout of lattice's own widgets, written only in terms
 * of named colours so every palette applies to it.
 */
static const gchar structure_css[] =
	/*
	 * Fallbacks for lattice's own colour names.  A palette's provider has
	 * a higher priority and redefines them; "system" emits no palette, so
	 * there they follow libadwaita's accent and card colours.
	 */
	"@define-color lattice_bubble_own_bg @accent_bg_color;\n"
	"@define-color lattice_bubble_own_fg @accent_fg_color;\n"
	"@define-color lattice_bubble_other_bg @card_bg_color;\n"
	"@define-color lattice_link @accent_color;\n"
	"@define-color lattice_mention_bg alpha(@warning_color, 0.25);\n"
	"@define-color lattice_dim_fg alpha(@window_fg_color, 0.55);\n"

	/* message bubbles (own messages; every message in compact mode has none) */
	".lattice-video-card { padding: 8px 10px; }\n"
	/* the room list's edge: a line shows where it can be dragged */
	".lattice-sidebar-handle > box { min-width: 3px; transition: background-color 150ms; }\n"
	".lattice-sidebar-handle:hover > box, .lattice-sidebar-handle:active > box { background-color: @accent_bg_color; }\n"
	/* the pinned messages banner, under the header */
	".lattice-pinned-bar { background-color: alpha(@accent_bg_color, 0.07); border-bottom: 1px solid"
	" alpha(@window_fg_color, 0.10); padding: 0 6px; }\n"
	".lattice-pinned-bar > button { padding: 4px 6px; }\n"
	".lattice-pinned-bar > button label { font-weight: normal; }\n"
	".lattice-pinned-bar > button label.lattice-pinned-title { color: @accent_color; font-weight: bold; }\n"
	/* the toolbar over the highlighted message, and the highlight */
	".lattice-message-toolbar { background-color: @popover_bg_color; color: @popover_fg_color; border-radius: 10px;"
	" padding: 2px; box-shadow: 0 1px 4px alpha(black, 0.22), 0 0 0 1px alpha(@window_fg_color, 0.10); }\n"
	".lattice-message-toolbar button { min-width: 30px; min-height: 30px; padding: 3px; border-radius: 8px; }\n"
	".lattice-message-toolbar button.lattice-pinned { color: @accent_color; }\n"
	".lattice-row-hovered { background-color: alpha(@window_fg_color, 0.05); border-radius: 10px; }\n"
	/* the normal state's message cursor (j / k): the accent, so it reads in every theme */
	".lattice-row-cursor { background-color: alpha(@accent_bg_color, 0.14); border-radius: 10px;"
	" box-shadow: inset 3px 0 0 0 @accent_bg_color; }\n"
	/* a menu made of buttons: without room the focus ring lies on its edge
	 * (a menu with pages is a stack, whose boxes libadwaita pads) */
	"popover.menu box.lattice-menu-box { padding: 6px; }\n"
	".lattice-message-menu .lattice-menu-item { padding: 6px 10px; }\n"
	".lattice-message-menu .lattice-menu-destructive { color: @error_color; }\n"
	".lattice-message-menu .lattice-menu-back { font-weight: bold; }\n"
	".lattice-share-qr { background-color: white; border-radius: 8px; padding: 8px; }\n"
	".lattice-video-card > overlay, .lattice-video-card aspectframe { border-radius: 8px; }\n"
	".lattice-video-placeholder { background-color: alpha(currentColor, 0.08); border-radius: 8px; }\n"
	".lattice-video-picture { background-color: black; }\n"
	".lattice-video-play { min-width: 64px; min-height: 64px; }\n"
	".lattice-video-window .lattice-video-controls { padding: 4px; }\n"
	".lattice-bubble { border-radius: 18px; padding: 7px 13px; }\n"
	".lattice-bubble.own { background-color: @lattice_bubble_own_bg; color: @lattice_bubble_own_fg; }\n"
	".lattice-bubble.other { background-color: @lattice_bubble_other_bg; }\n"
	".lattice-bubble.cont { border-top-left-radius: 6px; }\n"
	".lattice-bubble.own.cont { border-top-left-radius: 18px; border-top-right-radius: 6px; }\n"
	".lattice-bubble.own.failed { box-shadow: inset 0 0 0 1px @error_color; }\n"
	".lattice-bubble.own.sending { opacity: 0.75; }\n"

	/* the transcript and its rows */
	".lattice-transcript, .lattice-transcript > row { background: none; }\n"
	".lattice-transcript > row { padding: 0; border-radius: 0; }\n"
	".lattice-transcript > row:hover { background-color: alpha(currentColor, 0.03); }\n"
	".lattice-sender { font-weight: bold; }\n"
	".lattice-sender.hue-0 { color: @accent_color; }\n"
	".lattice-sender.hue-1 { color: @success_color; }\n"
	".lattice-sender.hue-2 { color: @warning_color; }\n"
	".lattice-sender.hue-3 { color: @error_color; }\n"
	".lattice-sender.hue-4 { color: @lattice_link; }\n"
	".lattice-sender.hue-5 { color: mix(@accent_color, @success_color, 0.5); }\n"
	".lattice-sender.hue-6 { color: mix(@warning_color, @error_color, 0.5); }\n"
	".lattice-sender.hue-7 { color: mix(@lattice_link, @warning_color, 0.5); }\n"
	".lattice-time { color: @lattice_dim_fg; font-size: smaller; font-feature-settings: \"tnum\"; }\n"
	".lattice-day-divider { color: @lattice_dim_fg; font-size: smaller; font-weight: bold; margin: 12px 0; }\n"
	".lattice-day-divider separator { background-color: alpha(currentColor, 0.25); }\n"
	".lattice-unread-marker { color: @accent_color; font-size: smaller; font-weight: bold; }\n"
	".lattice-unread-marker separator { background-color: alpha(@accent_color, 0.6); }\n"
	".lattice-state-event { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-body link { color: @lattice_link; }\n"
	".lattice-bubble.own .lattice-body link { color: inherit; }\n"
	".lattice-emote { font-style: italic; }\n"
	".lattice-emote-text, .lattice-emote-text > text { background-color: transparent; }\n"
	".lattice-notice { color: @lattice_dim_fg; }\n"
	".lattice-big-emoji { font-size: 34px; }\n"
	".lattice-deleted { color: @lattice_dim_fg; font-style: italic; }\n"
	".lattice-undecryptable { color: @warning_color; font-style: italic; }\n"
	".lattice-reply-quote { border-left: 3px solid @accent_color; border-radius: 0 8px 8px 0;"
	" background-color: alpha(currentColor, 0.06); padding: 3px 10px; font-size: smaller; }\n"
	".lattice-reply-quote .lattice-reply-sender { font-weight: bold; color: @accent_color; }\n"
	".lattice-bubble.own .lattice-reply-quote { border-left-color: currentColor; }\n"
	/* a quote in a message: the bar runs down every line it wraps onto */
	".lattice-quote { border-left: 3px solid alpha(currentColor, 0.35); padding-left: 8px; }\n"
	".lattice-bubble.own .lattice-quote { border-left-color: alpha(currentColor, 0.6); }\n"
	".lattice-bubble.own .lattice-reply-quote .lattice-reply-sender { color: inherit; }\n"
	/* code in a message (ui.code_style).  Ink, ground and edge are the
	 * colours of inline code's text, pill and border: invisible nodes of
	 * their own, since a label's text has none (lattice-gtk-code.c).
	 * The theme's and Slack's pill and all blocks stand on the view's colour, whatever
	 * bubble they are in.  Slack
	 * writes inline code red on light and orange on dark; a theme may
	 * define the two names itself */
	"@define-color lattice_code_slack_light rgb(224,30,90);\n"
	"@define-color lattice_code_slack_dark rgb(232,145,45);\n"
	/* the default look: a theme may define these three as well */
	"@define-color lattice_code_inline_fg @accent_color;\n"
	"@define-color lattice_code_inline_bg mix(@view_bg_color, @accent_color, 0.10);\n"
	"@define-color lattice_code_block_bg @view_bg_color;\n"
	".lattice-code-text label { line-height: 1.4; }\n"
	".lattice-code-ink.theme { color: @lattice_code_inline_fg; }\n"
	".lattice-code-ground.theme { color: @lattice_code_inline_bg; }\n"
	".lattice-code-edge.theme { color: mix(@lattice_code_inline_bg, @lattice_code_inline_fg, 0.25); }\n"
	".lattice-code-ink.slack { color: @lattice_code_slack_light; }\n"
	".lattice-code-ink.slack.dark { color: @lattice_code_slack_dark; }\n"
	".lattice-code-ground.slack { color: mix(@view_bg_color, @view_fg_color, 0.05); }\n"
	".lattice-code-edge.slack { color: mix(@view_bg_color, @view_fg_color, 0.2); }\n"
	/* Claude Code's pill is a shade off whatever it stands on, its text
	 * the message's own: a grey of the view would vanish on a grey bubble */
	".lattice-code-ground.claude-code { color: alpha(currentColor, 0.15); }\n"
	".lattice-code-edge.claude-code { color: transparent; }\n"
	".lattice-code-block { color: @view_fg_color; }\n"
	".lattice-code-block.theme { background-color: @lattice_code_block_bg;"
	" border: 1px solid mix(@lattice_code_block_bg, @accent_color, 0.3); border-radius: 8px; padding: 8px 12px;"
	" margin: 2px 0; }\n"
	".lattice-code-block.slack { background-color: mix(@view_bg_color, @view_fg_color, 0.04);"
	" border: 1px solid mix(@view_bg_color, @view_fg_color, 0.2); border-radius: 5px; padding: 8px 12px;"
	" margin: 2px 0; }\n"
	".lattice-code-block.claude-code { background-color: mix(@view_bg_color, @view_fg_color, 0.04);"
	" border: 1px solid mix(@view_bg_color, @view_fg_color, 0.14); border-radius: 12px; padding: 12px 16px;"
	" margin: 4px 0; }\n"
	".lattice-code-block.claude-code.dark { background-color: mix(@view_bg_color, black, 0.25); }\n"
	".lattice-code-block.claude-code label { line-height: 1.3; }\n"
	".lattice-code-language { color: alpha(@view_fg_color, 0.6); font-size: smaller; }\n"
	".lattice-code-copy { min-width: 26px; min-height: 26px; padding: 2px; color: alpha(@view_fg_color, 0.7); }\n"
	/* a theme's swatch in the preferences */
	".lattice-theme-swatch { border-radius: 5px; box-shadow: 0 0 0 1px alpha(currentColor, 0.25); }\n"
	".lattice-media { border-radius: 12px; background-color: @card_bg_color; }\n"
	/* paper is white in every theme */
	".lattice-page { background-color: white; box-shadow: 0 1px 4px alpha(black, 0.35); }\n"
	".lattice-media-badge { background-color: alpha(black, 0.45); color: white; border-radius: 999px;"
	" padding: 2px 8px; font-size: smaller; }\n"
	".lattice-file-card { background-color: @card_bg_color; color: @card_fg_color; border-radius: 12px; padding: 8px 12px;"
	" border: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-file-card .lattice-file-name { font-weight: bold; }\n"
	".lattice-media-caption { margin-top: 2px; }\n"
	".lattice-room-group-header { margin: 0; }\n"
	".lattice-room-group-row { margin: 2px 6px 0 6px; padding: 2px 6px; min-height: 0; }\n"
	".lattice-room-group-rows { padding-top: 2px; }\n"
	".lattice-pane-active headerbar { box-shadow: inset 0 -2px @accent_bg_color; }\n"
	/* the minibuffer (lattice-gtk-keys.c): matches, status line, hints */
	/* floats over the window's bottom, a little see-through */
	".lattice-minibuffer { border-top: 1px solid alpha(@accent_bg_color, 0.45);"
	" box-shadow: 0 -6px 18px alpha(black, 0.25); }\n"
	".lattice-minibuffer-list { background-color: alpha(@popover_bg_color, 0.92); padding: 6px 0; }\n"
	".lattice-minibuffer-row { padding: 3px 14px; }\n"
	".lattice-minibuffer-row.selected { background-color: alpha(@accent_bg_color, 0.30); }\n"
	".lattice-minibuffer-row.selected .lattice-minibuffer-name { font-weight: bold; }\n"
	".lattice-minibuffer-row:hover { background-color: alpha(@accent_bg_color, 0.14); }\n"
	".lattice-minibuffer-row.selected:hover { background-color: alpha(@accent_bg_color, 0.36); }\n"
	/* the sticker picker's selection, whoever has the keyboard */
	".lattice-sticker-cell { padding: 4px; }\n"
	".lattice-sticker-cell.lattice-sticker-selected { background-color: alpha(@accent_bg_color, 0.30);"
	" box-shadow: inset 0 0 0 2px @accent_bg_color; }\n"
	".lattice-minibuffer-note { background-color: alpha(@popover_bg_color, 0.92); padding: 4px 14px 6px 14px; }\n"
	".lattice-minibuffer-action .lattice-minibuffer-name { color: @accent_color; }\n"
	".lattice-minibuffer-status { background-color: alpha(@headerbar_bg_color, 0.95); padding: 6px 14px;"
	" font-family: monospace; }\n"
	".lattice-minibuffer-hints { background-color: alpha(@window_bg_color, 0.92); padding: 5px 14px 7px 14px;"
	" font-family: monospace; font-size: 0.92em; }\n"
	".lattice-poll-card, .lattice-location-card { background-color: @card_bg_color; border-radius: 12px;"
	" padding: 10px 12px; border: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-poll-question { font-weight: bold; }\n"
	".lattice-poll-answer { border-radius: 8px; padding: 4px 8px; }\n"
	".lattice-poll-answer.selected { background-color: alpha(@accent_bg_color, 0.18); }\n"
	".lattice-poll-answer.winning label { font-weight: bold; }\n"
	".lattice-poll-answer progressbar trough { min-height: 6px; }\n"
	".lattice-poll-answer progressbar progress { min-height: 6px; background-color: @accent_bg_color; }\n"
	".lattice-location-title { font-weight: bold; }\n"
	/* games (lattice-gtk-game.c): the row's card and the pop-out window */
	".lattice-game-card { background-color: @card_bg_color; color: @card_fg_color; border-radius: 12px;"
	" padding: 10px 12px; border: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-game-title { font-weight: bold; }\n"
	".lattice-game-turn { color: @accent_color; font-weight: bold; }\n"
	".lattice-chess-square { min-width: 30px; min-height: 30px; padding: 0; margin: 0; border-radius: 0;"
	" font-size: 21px; box-shadow: none; }\n"
	".lattice-chess-square.large { min-width: 60px; min-height: 60px; font-size: 42px; }\n"
	/* on a phone */
	".lattice-chess-square.compact { min-width: 20px; min-height: 26px; font-size: 17px; }\n"
	".lattice-chess-square.large.compact { min-width: 32px; min-height: 36px; font-size: 28px; }\n"
	".lattice-chess-square.light { background-color: alpha(@accent_bg_color, 0.12); }\n"
	".lattice-chess-square.dark { background-color: alpha(@accent_bg_color, 0.42); }\n"
	".lattice-chess-square.last { background-color: alpha(@warning_color, 0.40); }\n"
	".lattice-chess-square.selected { background-color: alpha(@success_color, 0.55); }\n"
	".lattice-chess-square.target { box-shadow: inset 0 0 0 3px alpha(@success_color, 0.85); }\n"
	".lattice-chess-square.check { background-color: alpha(@error_color, 0.60); }\n"
	".lattice-chess-coord { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-sea-cell { min-width: 20px; min-height: 20px; padding: 0; margin: 0; border-radius: 0;"
	" background-color: alpha(@accent_bg_color, 0.12); box-shadow: inset 0 0 0 1px alpha(currentColor, 0.10);"
	" font-size: 12px; }\n"
	".lattice-sea-cell.large { min-width: 34px; min-height: 34px; font-size: 18px; }\n"
	".lattice-sea-cell.compact { min-width: 17px; min-height: 20px; }\n"
	".lattice-sea-cell.large.compact { min-width: 25px; min-height: 28px; font-size: 16px; }\n"
	".lattice-sea-cell.ship { background-color: alpha(currentColor, 0.35); }\n"
	".lattice-sea-cell.miss { color: @lattice_dim_fg; }\n"
	".lattice-sea-cell.hit { background-color: alpha(@warning_color, 0.55); }\n"
	".lattice-sea-cell.sunk { background-color: alpha(@error_color, 0.65); }\n"
	".lattice-sea-cell.pending { background-color: alpha(@accent_bg_color, 0.45); }\n"
	".lattice-playing-card { background-color: @view_bg_color; color: @view_fg_color; border-radius: 5px;"
	" border: 1px solid alpha(currentColor, 0.25); padding: 2px 6px; font-weight: bold; min-width: 22px; }\n"
	".lattice-playing-card.large { padding: 6px 10px; font-size: 1.4em; min-width: 36px; }\n"
	".lattice-playing-card.red { color: @error_color; }\n"
	".lattice-playing-card.down { background-color: alpha(@accent_bg_color, 0.55); color: @accent_fg_color; }\n"
	".lattice-card-seat { padding: 4px 6px; border-radius: 8px; }\n"
	".lattice-card-seat.turn { background-color: alpha(@accent_bg_color, 0.18); }\n"
	".lattice-live-bar { background-color: alpha(@accent_bg_color, 0.10); border-bottom: 1px solid"
	" alpha(currentColor, 0.08); padding: 4px 12px; }\n"
	".lattice-meta { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-failed { color: @error_color; font-size: smaller; font-weight: bold; }\n"
	".lattice-mention { background-color: @lattice_mention_bg; border-radius: 6px; }\n"
	".lattice-reaction { border-radius: 999px; padding: 1px 9px; min-height: 24px;"
	" background-color: alpha(@accent_bg_color, 0.12); border: 1px solid transparent; }\n"
	".lattice-reaction:hover { background-color: alpha(@accent_bg_color, 0.22); }\n"
	".lattice-reaction.mine { background-color: alpha(@accent_bg_color, 0.30); border-color: @accent_color; }\n"
	".lattice-reaction label { font-feature-settings: \"tnum\"; }\n"
	".lattice-encrypted-badge { color: @success_color; }\n"
	".lattice-unverified-badge { color: @warning_color; font-size: smaller; }\n"
	".lattice-verified-badge { color: @success_color; font-size: smaller; }\n"
	".lattice-undecryptable-badge { color: @error_color; font-size: smaller; }\n"
	".lattice-shield-verified { color: @success_color; }\n"
	".lattice-shield-unverified { color: @warning_color; }\n"
	".lattice-shield-changed { color: @error_color; }\n"
	".lattice-security-warning { background-color: alpha(@warning_color, 0.12); border: 1px solid alpha(@warning_color, 0.4);"
	" border-radius: 10px; padding: 8px 12px; }\n"
	".lattice-security-warning .lattice-security-warning-title { font-weight: bold; color: @warning_color; }\n"
	".lattice-sas-emoji { font-size: 40px; }\n"
	".lattice-sas-name { font-size: smaller; font-weight: bold; }\n"
	".lattice-sas-tile { background-color: alpha(currentColor, 0.06); border-radius: 12px; padding: 10px 6px;"
	" min-width: 76px; }\n"
	".lattice-sas-decimals { font-size: 28px; font-weight: bold; font-feature-settings: \"tnum\"; }\n"
	".lattice-recovery-key { font-family: monospace; font-size: larger; background-color: alpha(currentColor, 0.06);"
	" border-radius: 8px; padding: 12px; }\n"
	".lattice-qr { background-color: white; border-radius: 8px; padding: 12px; }\n"
	".lattice-jump-pill { border-radius: 999px; padding: 6px 14px; box-shadow: 0 2px 8px alpha(black, 0.25); }\n"

	/* widgets: cards on the dashboard and in the room info sidebar */
	".lattice-widget-card { padding: 10px 12px; }\n"
	".lattice-widget-card .lattice-widget-header { min-height: 28px; }\n"
	".lattice-widget-card.lattice-widget-cursor { outline: 2px solid @accent_color; outline-offset: -2px; }\n"
	".lattice-widget-stat { font-size: 32px; font-weight: 800; font-feature-settings: \"tnum\"; }\n"
	".lattice-widget-badge { color: @accent_color; border: 1px solid alpha(@accent_color, 0.5); border-radius: 999px;"
	" padding: 0 7px; font-size: smaller; font-weight: bold; }\n"
	".lattice-widget-list, .lattice-widget-list row { background: none; }\n"
	".lattice-widget-list row { border-radius: 6px; }\n"
	".lattice-room-badge { color: @accent_color; background-color: alpha(@accent_color, 0.12); border-radius: 999px;"
	" padding: 3px 10px; font-size: smaller; font-weight: bold; }\n"
	".lattice-room-info row.error { color: @destructive_color; }\n"

	/* the room list */
	".lattice-unread-badge { background-color: @accent_bg_color; color: @accent_fg_color;"
	" border-radius: 999px; padding: 0 7px; min-height: 18px; font-size: smaller; font-weight: bold; }\n"
	".lattice-unread-badge.highlight { background-color: @destructive_bg_color; color: @destructive_fg_color; }\n"
	/* its label is empty, but as tall as a line of its font */
	".lattice-unread-dot { background-color: @accent_bg_color; border-radius: 999px; min-width: 10px; min-height: 10px;"
	" font-size: 1px; }\n"
	".lattice-invite-badge { color: @accent_color; border: 1px solid @accent_color; border-radius: 999px;"
	" padding: 0 7px; min-height: 18px; font-size: smaller; font-weight: bold; }\n"
	".lattice-ai-mark { color: @accent_color; font-size: smaller; font-style: italic; }\n"
	".lattice-presence-dot { min-width: 10px; min-height: 10px; border-radius: 9999px;"
	" border: 2px solid @window_bg_color; }\n"
	".lattice-presence-dot.online { background-color: @success_color; }\n"
	".lattice-presence-dot.away { background-color: @warning_color; }\n"
	".lattice-ai-mark.spam { color: @warning_color; }\n"
	".lattice-room-row { padding: 6px 4px; border-radius: 8px; }\n"
	".lattice-room-row .lattice-room-preview, .lattice-room-row .lattice-room-time"
	" { color: @lattice_dim_fg; font-size: smaller; }\n"
	/* an unread room's text stands out from the text colour of the others:
	 * towards white in a dark window (.lattice-dark), else towards black */
	".lattice-room-row.unread .lattice-room-name, .lattice-room-row.unread .lattice-room-preview"
	" { font-weight: 800; color: mix(@window_fg_color, black, 0.85); }\n"
	".lattice-dark .lattice-room-row.unread .lattice-room-name,"
	" .lattice-dark .lattice-room-row.unread .lattice-room-preview"
	" { color: mix(@window_fg_color, white, 0.85); }\n"
	".lattice-room-row.invite .lattice-room-preview { font-style: italic; }\n"
	".lattice-room-icon { color: @lattice_dim_fg; }\n"

	/* the spaces rail */
	".lattice-space-rail { padding: 6px 4px; border-right: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-space-button { padding: 3px; border-radius: 12px; min-width: 0; min-height: 0; }\n"
	".lattice-space-button:checked { background-color: alpha(@accent_bg_color, 0.30); }\n"
	".lattice-space-button:drop(active) { background-color: alpha(@accent_bg_color, 0.45); box-shadow: none; }\n"
	".lattice-space-badge { background-color: @accent_bg_color; color: @accent_fg_color; border-radius: 999px;"
	/* one or two digits make a circle, whatever the height of the font's line */
	" padding: 0 3px; min-width: 12px; min-height: 18px; font-size: x-small; font-weight: bold; }\n"
	".lattice-space-badge.highlight { background-color: @destructive_bg_color; color: @destructive_fg_color; }\n"

	/* the composer */
	".lattice-composer { border-radius: 20px; background-color: @card_bg_color; padding: 2px 12px;"
	" border: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-composer textview, .lattice-composer textview > text { background: none; }\n"
	".lattice-composer-placeholder { color: @lattice_dim_fg; }\n"
	".lattice-composer-banner { background-color: alpha(@accent_bg_color, 0.12); border-radius: 12px;"
	" padding: 4px 6px 4px 12px; font-size: smaller; }\n"
	".lattice-completion { background-color: @popover_bg_color; border-radius: 12px; padding: 4px;"
	" border: 1px solid alpha(currentColor, 0.1); }\n"
	".lattice-completion row { border-radius: 8px; padding: 4px 8px; }\n"
	".lattice-completion-active { background-color: alpha(@accent_bg_color, 0.30); }\n"
	".lattice-completion .lattice-completion-detail { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-attachment-chip { background-color: @card_bg_color; border-radius: 999px; padding: 2px 4px 2px 12px;"
	" border: 1px solid alpha(currentColor, 0.1); }\n"

	/* calls: the room list icon, the banners, the grid, the controls */
	".lattice-room-call { color: @success_color; }\n"
	".lattice-call-banner { background-color: alpha(@success_bg_color, 0.14); border-radius: 14px;"
	" padding: 8px 8px 8px 14px; margin: 8px 12px 0 12px; border: 1px solid alpha(@success_color, 0.25); }\n"
	".lattice-call-banner .lattice-call-banner-icon { color: @success_color; }\n"
	".lattice-call-banner .lattice-call-banner-detail { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-call-view { background-color: mix(@window_bg_color, black, 0.35); }\n"
	".lattice-call-status { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-call-status.encrypted { color: @success_color; }\n"
	".lattice-call-status.unencrypted { color: @warning_color; }\n"
	".lattice-call-tile { background-color: mix(@window_bg_color, black, 0.55); border-radius: 18px; }\n"
	".lattice-typing { color: @lattice_dim_fg; font-size: smaller; font-style: italic; }\n"
	".lattice-call-pip { padding: 0; border-radius: 10px; min-width: 128px; min-height: 72px;"
	" background-color: mix(@window_bg_color, black, 0.55); }\n"
	".lattice-call-tile.local { background-color: mix(@window_bg_color, black, 0.45); }\n"
	".lattice-call-ring { border-radius: 18px; border: 3px solid transparent; }\n"
	".lattice-call-ring.speaking { border-color: @accent_color; box-shadow: 0 0 14px alpha(@accent_color, 0.45); }\n"
	".lattice-call-name { background-color: alpha(black, 0.55); color: white; border-radius: 999px;"
	" padding: 3px 10px 3px 8px; font-size: smaller; font-weight: bold; }\n"
	".lattice-call-name .lattice-call-muted { color: @destructive_color; }\n"
	".lattice-call-shield { background-color: alpha(black, 0.55); color: white; border-radius: 999px; padding: 4px; }\n"
	".lattice-call-shield.unverified { color: @warning_color; }\n"
	".lattice-call-controls { background-color: @card_bg_color; border-radius: 999px; padding: 8px 10px;"
	" box-shadow: 0 2px 12px alpha(black, 0.30); border: 1px solid alpha(currentColor, 0.08); }\n"
	".lattice-call-control { min-width: 46px; min-height: 46px; border-radius: 999px; padding: 0;"
	" background-color: alpha(currentColor, 0.10); }\n"
	".lattice-call-control.off { background-color: @destructive_bg_color; color: @destructive_fg_color; }\n"
	".lattice-call-control.on { background-color: @accent_bg_color; color: @accent_fg_color; }\n"
	".lattice-call-stage { background-color: black; border-radius: 18px; }\n"
	"menubutton.lattice-call-control > button { min-width: 46px; min-height: 46px; border-radius: 999px;"
	" padding: 0; background: none; }\n"
	".lattice-call-hangup { min-width: 58px; min-height: 46px; border-radius: 999px;"
	" background-color: @destructive_bg_color; color: @destructive_fg_color; }\n"
	".lattice-call-incoming { background-color: @popover_bg_color; border-radius: 20px; padding: 14px 16px;"
	" box-shadow: 0 6px 28px alpha(black, 0.40); border: 1px solid alpha(currentColor, 0.10); margin: 58px 14px 14px 14px; }\n"
	".lattice-call-incoming .lattice-call-incoming-detail { color: @lattice_dim_fg; font-size: smaller; }\n"
	".lattice-call-accept { min-width: 46px; min-height: 46px; border-radius: 999px;"
	" background-color: @success_bg_color; color: @success_fg_color; }\n"
	".lattice-call-decline { min-width: 46px; min-height: 46px; border-radius: 999px;"
	" background-color: @destructive_bg_color; color: @destructive_fg_color; }\n"

	/* fingers (lattice-gtk-touch.c): the bar over a held text and what a
	 * held button says; the rest in the touch layout only: targets a
	 * fingertip hits, and no highlight left where it was lifted */
	".lattice-text-bar > contents { padding: 3px; border-radius: 12px; }\n"
	".lattice-text-bar button { min-height: 38px; padding: 0 12px; }\n"
	".lattice-touch-tip > contents { padding: 8px 12px; border-radius: 10px; }\n"
	".lattice-touch popover.menu button.flat, .lattice-touch popover.menu modelbutton,"
	" .lattice-touch .lattice-message-menu .lattice-menu-item { min-height: 24px; padding: 9px 14px; }\n"
	".lattice-touch .lattice-reaction { min-height: 32px; padding: 1px 12px; }\n"
	".lattice-touch .lattice-room-group-row { min-height: 34px; }\n"
	/* a choice beside a long description was cut to "a..." */
	".lattice-touch row.combo box.suffixes > listview.inline { min-width: 76px; }\n"
	/* above the composer: "Copied" lay on the field to paste in */
	".lattice-touch .lattice-completion row { padding: 10px 12px; }\n"
	".lattice-touch .lattice-minibuffer-row { padding: 11px 14px; }\n"
	".lattice-touch .lattice-minibuffer-list, .lattice-touch .lattice-minibuffer-note"
	" { background-color: @popover_bg_color; }\n"
	".lattice-touch .lattice-minibuffer-status { background-color: @headerbar_bg_color; }\n"
	".lattice-minibuffer-buttons { background-color: @headerbar_bg_color; padding: 4px 14px 12px 14px; }\n"
	".lattice-touch accelerator { font-size: 0; opacity: 0; }\n"
	".lattice-touch toast { margin-bottom: 84px; }\n"
	".lattice-touch .lattice-jump-pill { padding: 9px 16px; }\n"
	".lattice-touch .lattice-transcript > row:hover { background: none; }\n";

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_theme_finalize(
	GObject *object
){
	LatticeTheme *self;

	self = LATTICE_THEME(object);
	g_free(self->nick);
	g_free(self->label);
	g_free(self->css);
	g_clear_pointer(&self->colors, g_hash_table_unref);
	G_OBJECT_CLASS(lattice_theme_parent_class)->finalize(object);
}

static void
lattice_theme_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeTheme *self;

	self = LATTICE_THEME(object);
	switch (prop_id)
	{
	case PROP_NICK:
		g_value_set_string(value, self->nick);
		break;
	case PROP_LABEL:
		g_value_set_string(value, self->label);
		break;
	case PROP_VARIANT:
		g_value_set_enum(value, self->variant);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_theme_class_init(
	LatticeThemeClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_theme_finalize;
	object_class->get_property = lattice_theme_get_property;

	/**
	 * LatticeTheme:nick:
	 *
	 * The identifier used in `ui.theme`.
	 */
	props[PROP_NICK] = g_param_spec_string("nick", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeTheme:label:
	 *
	 * The human-readable name.
	 */
	props[PROP_LABEL] = g_param_spec_string("label", NULL, NULL, NULL,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeTheme:variant:
	 *
	 * Light, dark or follow the desktop.
	 */
	props[PROP_VARIANT] = g_param_spec_enum("variant", NULL, NULL, LATTICE_TYPE_THEME_VARIANT,
	                                        LATTICE_THEME_VARIANT_SYSTEM,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_theme_init(
	LatticeTheme *self
){
	self->colors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static const GEnumValue variant_values[] = {
	{ LATTICE_THEME_VARIANT_SYSTEM, "LATTICE_THEME_VARIANT_SYSTEM", "system" },
	{ LATTICE_THEME_VARIANT_LIGHT, "LATTICE_THEME_VARIANT_LIGHT", "light" },
	{ LATTICE_THEME_VARIANT_DARK, "LATTICE_THEME_VARIANT_DARK", "dark" },
	{ 0, NULL, NULL }
};

/**
 * lattice_theme_variant_get_type:
 *
 * Returns: the #GType of #LatticeThemeVariant
 */
GType
lattice_theme_variant_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeThemeVariant"),
		                                              variant_values));
	return (GType)id;
}

/* ── parsing ─────────────────────────────────────────────────────────── */

/*
 * lattice_theme_normalize_hex_internal:
 *
 * Accepts #rgb or #rrggbb (any case) and returns lowercase #rrggbb, or
 * NULL for anything else (named colours, rgb(), expressions).
 */
gchar *
lattice_theme_normalize_hex_internal(
	const gchar *text
){
	gsize len;
	guint i;

	if (text == NULL || text[0] != '#')
		return NULL;
	len = strlen(text);
	for (i = 1; i < len; i++)
	{
		if (!g_ascii_isxdigit(text[i]))
			return NULL;
	}
	if (len == 7)
		return g_ascii_strdown(text, -1);
	if (len == 4)
		return g_ascii_strdown((gchar[]){ '#', text[1], text[1], text[2], text[2], text[3], text[3], '\0' }, -1);
	return NULL;
}

/*
 * parse_colors:
 *
 * Fills @self->colors from every `@define-color name value;` in the CSS.
 * Later definitions win, as they do in GTK.
 */
static void
parse_colors(
	LatticeTheme *self
){
	g_autoptr(GRegex) re = NULL;
	g_autoptr(GMatchInfo) match = NULL;

	re = g_regex_new("@define-color\\s+([A-Za-z0-9_]+)\\s+([^;\\s]+)\\s*;", 0, 0, NULL);
	g_regex_match(re, self->css, 0, &match);
	while (g_match_info_matches(match))
	{
		g_autofree gchar *name = g_match_info_fetch(match, 1);
		g_autofree gchar *value = g_match_info_fetch(match, 2);
		gchar *hex = lattice_theme_normalize_hex_internal(value);

		if (hex != NULL)
			g_hash_table_replace(self->colors, g_steal_pointer(&name), hex);
		g_match_info_next(match, NULL);
	}
}

/*
 * Colours libadwaita uses that most palettes do not name, each with the
 * colour it should follow.  Without them a palette's look stops at
 * libadwaita's defaults: a sidebar nested in another split view (the
 * threads pane) uses the "secondary" sidebar colours, and an unfocused
 * window the backdrop ones, so they showed libadwaita's grey inside a
 * themed window.
 */
static const gchar * const derived_colors[][2] = {
	{ "secondary_sidebar_bg_color", "sidebar_bg_color" },
	{ "secondary_sidebar_fg_color", "sidebar_fg_color" },
	{ "secondary_sidebar_backdrop_color", "sidebar_bg_color" },
	{ "sidebar_backdrop_color", "sidebar_bg_color" },
	{ "headerbar_backdrop_color", "headerbar_bg_color" },
};

/*
 * add_derived_colors:
 *
 * Appends each derived colour the CSS lacks, with its source's value,
 * when the source is defined (a "system" theme defines nothing and gets
 * nothing: libadwaita's own colours stay consistent).
 */
static void
add_derived_colors(
	LatticeTheme *self
){
	GString *extra;
	guint i;

	extra = g_string_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(derived_colors); i++)
	{
		const gchar *source;

		if (g_hash_table_contains(self->colors, derived_colors[i][0]))
			continue;
		source = g_hash_table_lookup(self->colors, derived_colors[i][1]);
		if (source != NULL)
			g_string_append_printf(extra, "@define-color %s %s;\n", derived_colors[i][0], source);
	}
	if (extra->len > 0)
	{
		gchar *css = g_strconcat(self->css, "\n/* derived (lattice) */\n", extra->str, NULL);

		g_free(self->css);
		self->css = css;
		parse_colors(self);
	}
	g_string_free(extra, TRUE);
}

/**
 * lattice_theme_new_from_css:
 * @nick: identifier as used in `ui.theme`
 * @label: human-readable name
 * @variant: light, dark or system
 * @css: the palette CSS
 *
 * Returns: (transfer full): a new #LatticeTheme
 */
LatticeTheme *
lattice_theme_new_from_css(
	const gchar          *nick,
	const gchar          *label,
	LatticeThemeVariant   variant,
	const gchar          *css
){
	LatticeTheme *self;

	g_return_val_if_fail(nick != NULL, NULL);
	g_return_val_if_fail(css != NULL, NULL);

	self = g_object_new(LATTICE_TYPE_THEME, NULL);
	self->nick = g_strdup(nick);
	self->label = g_strdup(label != NULL ? label : nick);
	self->variant = variant;
	self->css = g_strdup(css);
	parse_colors(self);
	add_derived_colors(self);
	return self;
}

/*
 * palette_css:
 *
 * Renders a built-in palette as @define-color lines covering every
 * required colour.
 */
static gchar *
palette_css(
	const Palette *p
){
	return g_strdup_printf(
		"@define-color window_bg_color %s;\n@define-color window_fg_color %s;\n"
		"@define-color view_bg_color %s;\n@define-color view_fg_color %s;\n"
		"@define-color headerbar_bg_color %s;\n@define-color headerbar_fg_color %s;\n"
		"@define-color sidebar_bg_color %s;\n@define-color sidebar_fg_color %s;\n"
		"@define-color card_bg_color %s;\n@define-color card_fg_color %s;\n"
		"@define-color popover_bg_color %s;\n@define-color popover_fg_color %s;\n"
		"@define-color dialog_bg_color %s;\n@define-color dialog_fg_color %s;\n"
		"@define-color accent_bg_color %s;\n@define-color accent_fg_color %s;\n"
		"@define-color accent_color %s;\n@define-color destructive_bg_color %s;\n"
		"@define-color destructive_color %s;\n@define-color success_color %s;\n"
		"@define-color warning_color %s;\n@define-color error_color %s;\n"
		"@define-color lattice_bubble_own_bg %s;\n@define-color lattice_bubble_own_fg %s;\n"
		"@define-color lattice_bubble_other_bg %s;\n@define-color lattice_link %s;\n"
		"@define-color lattice_mention_bg %s;\n@define-color lattice_dim_fg %s;\n",
		p->window_bg, p->window_fg, p->view_bg, p->view_fg, p->headerbar_bg, p->window_fg,
		p->sidebar_bg, p->window_fg, p->card_bg, p->window_fg, p->popover_bg, p->window_fg,
		p->popover_bg, p->window_fg, p->accent_bg, p->accent_fg, p->accent, p->destructive,
		p->destructive, p->success, p->warning, p->error, p->own_bg, p->own_fg, p->other_bg,
		p->link, p->mention_bg, p->dim_fg);
}

static LatticeTheme *
theme_from_palette(
	const Palette *p
){
	g_autofree gchar *css = palette_css(p);
	LatticeTheme *theme;

	theme = lattice_theme_new_from_css(p->nick, p->label, p->variant, css);
	if (!p->emit_css)
	{
		/* "system" keeps colours for the TUI but gives GTK no overrides. */
		g_free(theme->css);
		theme->css = g_strdup("");
	}
	return theme;
}

/* lattice_theme_clean_text_internal: see lattice-theme-private.h */
gchar *
lattice_theme_clean_text_internal(
	const gchar *text,
	guint        max
){
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	g_autofree gchar *clean = lattice_rich_strip_controls(valid, -1);

	g_strdelimit(clean, "\t\n", ' ');
	g_strstrip(clean);
	return g_utf8_substring(clean, 0, MIN(g_utf8_strlen(clean, -1), (glong)max));
}

/* lattice_theme_read_internal: see lattice-theme-private.h */
gchar *
lattice_theme_read_internal(
	GFile         *file,
	gsize         *len,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GFileInputStream) stream = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *text = NULL;

	/* a pipe or a device never ends (or never starts) */
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, cancellable, &local);
	if (info != NULL && g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "Not a file");
		return NULL;
	}
	if (info != NULL)
		stream = g_file_read(file, cancellable, &local);
	/* one byte past the cap tells a file that is too large, and no more
	 * than that is ever read */
	text = g_malloc(LATTICE_THEME_MAX_FILE_SIZE + 2);
	if (stream == NULL ||
	    !g_input_stream_read_all(G_INPUT_STREAM(stream), text, LATTICE_THEME_MAX_FILE_SIZE + 1, len, cancellable,
	                             &local))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_IO, local->message);
		return NULL;
	}
	text[*len] = '\0';
	if (*len > LATTICE_THEME_MAX_FILE_SIZE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "Too large for a theme (more than %d KiB)",
		            LATTICE_THEME_MAX_FILE_SIZE / 1024);
		return NULL;
	}
	if (memchr(text, '\0', *len) != NULL || !g_utf8_validate(text, (gssize)*len, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "Not a text file (binary, or not UTF-8)");
		return NULL;
	}
	return g_realloc(g_steal_pointer(&text), *len + 1);
}

/* A CSS theme: its header (label, variant) and the CSS as it is. */
static LatticeTheme *
parse_css(
	const gchar *nick,
	const gchar *text
){
	g_autoptr(GRegex) header = g_regex_new("^/\\*\\s*lattice-theme:(.*?)\\*/", 0, 0, NULL);
	g_autoptr(GMatchInfo) m = NULL;
	g_autofree gchar *label = NULL;
	LatticeThemeVariant variant = LATTICE_THEME_VARIANT_DARK;

	if (g_regex_match(header, text, 0, &m))
	{
		g_autofree gchar *attrs = g_match_info_fetch(m, 1);
		g_autoptr(GRegex) lre = g_regex_new("label=\"([^\"]{1,64})\"", 0, 0, NULL);
		g_autoptr(GMatchInfo) lm = NULL;

		if (g_regex_match(lre, attrs, 0, &lm))
		{
			g_autofree gchar *raw = g_match_info_fetch(lm, 1);

			label = lattice_theme_clean_text_internal(raw, LATTICE_THEME_MAX_LABEL);
		}
		if (strstr(attrs, "variant=light") != NULL)
			variant = LATTICE_THEME_VARIANT_LIGHT;
	}
	return lattice_theme_new_from_css(nick, label != NULL && *label != '\0' ? label : nick, variant, text);
}

/* lattice_theme_parse_internal: see lattice-theme-private.h */
LatticeTheme *
lattice_theme_parse_internal(
	const gchar  *nick,
	const gchar  *text,
	gboolean      json,
	gchar       **ignored,
	GError      **error
){
	if (ignored != NULL)
		*ignored = NULL;
	if (json)
		return lattice_theme_parse_json_internal(nick, text, ignored, error);
	return parse_css(nick, text);
}

/* lattice_theme_has_colors_internal: see lattice-theme-private.h */
gboolean
lattice_theme_has_colors_internal(
	LatticeTheme *self
){
	return g_hash_table_size(self->colors) > 0;
}

/*
 * colors_only:
 *
 * @self with nothing but the colours lattice can read in it: the CSS is
 * written again from the checked names and values, no text of the file is
 * copied.
 */
static LatticeTheme *
colors_only(
	LatticeTheme *self
){
	g_autoptr(GList) names = g_list_sort(g_hash_table_get_keys(self->colors), (GCompareFunc)strcmp);
	g_autoptr(GString) css = g_string_new(NULL);
	GList *l;

	for (l = names; l != NULL; l = l->next)
		g_string_append_printf(css, "@define-color %s %s;\n", (const gchar *)l->data,
		                       (const gchar *)g_hash_table_lookup(self->colors, l->data));
	return lattice_theme_new_from_css(self->nick, self->label, self->variant, css->str);
}

/*
 * load_file:
 *
 * lattice_theme_new_from_file(), and in @notice (optional) what of the
 * file is not used, as one line, or NULL: a JSON theme's unknown keys, or
 * why only the colours of a CSS theme are.
 *
 * GTK follows @import and url() in any CSS it is given, so a file put in
 * the theme folder by hand passes the check an import does.  One that
 * fails it keeps its colours, so a theme the user had does not disappear;
 * one without any has nothing left and is refused.
 */
static LatticeTheme *
load_file(
	const gchar  *path,
	gchar       **notice,
	GError      **error
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autofree gchar *base = g_path_get_basename(path);
	g_autofree gchar *text = NULL;
	g_autofree gchar *unknown = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(GError) refused = NULL;
	LatticeTheme *theme = NULL;
	gboolean json = g_str_has_suffix(base, ".json");
	gboolean styles;
	gsize len;
	gchar *dot;

	if (notice != NULL)
		*notice = NULL;
	dot = strrchr(base, '.');
	if (dot != NULL)
		*dot = '\0';
	if (*base == '\0')
		g_set_error_literal(&local, LATTICE_ERROR, LATTICE_ERROR_THEME, "Empty theme name");
	else if ((text = lattice_theme_read_internal(file, &len, NULL, &local)) != NULL)
		theme = lattice_theme_parse_internal(base, text, json, &unknown, &local);
	if (theme != NULL && !json && !lattice_theme_check_css_internal(text, &styles, &refused))
	{
		LatticeTheme *whole = theme;

		theme = lattice_theme_has_colors_internal(whole) ? colors_only(whole) : NULL;
		g_object_unref(whole);
		if (theme == NULL)
			local = g_steal_pointer(&refused);
	}
	if (theme == NULL)
		g_set_error(error, local->domain, local->code, "%s: %s", path, local->message);
	else if (notice != NULL && refused != NULL)
		*notice = g_strdup_printf("only its colours are used. %s", refused->message);
	else if (notice != NULL && unknown != NULL)
		*notice = g_strdup_printf("ignoring unknown keys: %s", unknown);
	return theme;
}

/**
 * lattice_theme_new_from_file:
 * @path: a `.css` or `.json` theme file
 * @error: return location for a #GError
 *
 * The nick is the file name without its extension.
 *
 * A `.json` file is an object with `name` (the label), `variant`
 * (`light` or `dark`) and `colors` (names to `#rgb` or `#rrggbb`).  It
 * is refused whole when any of them is missing or malformed; other keys
 * are ignored.
 *
 * In any other file an optional first-line CSS header
 * `lattice-theme: label="..." variant=light|dark` sets the label and
 * variant (default: the nick, dark).  CSS that loads other files
 * (`@import`, `url()`), or is too broken to tell, gives a theme with the
 * file's colours and nothing else, or an error when it has none.
 *
 * Reads the disk (blocking): for worker threads, command-line tools and
 * tests.
 *
 * Returns: (transfer full) (nullable): the theme, or %NULL on error
 */
LatticeTheme *
lattice_theme_new_from_file(
	const gchar  *path,
	GError      **error
){
	g_return_val_if_fail(path != NULL, NULL);
	return load_file(path, NULL, error);
}

/**
 * lattice_theme_get_user_dir:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/lattice/themes`
 */
gchar *
lattice_theme_get_user_dir(void)
{
	return g_build_filename(g_get_user_config_dir(), "lattice", "themes", NULL);
}

/*
 * add_dir:
 *
 * The valid `.css` and `.json` themes of @dir_path, sorted by file name;
 * one whose nick is already in @out replaces it when @user (the user's
 * theme folder; a .json file so wins over a .css one of the same name),
 * and is skipped otherwise (a shipped theme never shadows another).
 */
static void
add_dir(
	GPtrArray   *out,
	const gchar *dir_path,
	gboolean     user
){
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = NULL;
	const gchar *name;
	guint i;
	guint j;

	dir = (dir_path != NULL) ? g_dir_open(dir_path, 0, NULL) : NULL;
	if (dir == NULL)
		return;
	names = g_ptr_array_new_with_free_func(g_free);
	while ((name = g_dir_read_name(dir)) != NULL)
	{
		if ((g_str_has_suffix(name, ".css") || g_str_has_suffix(name, ".json")) && name[0] != '.')
			g_ptr_array_add(names, g_strdup(name));
	}
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);

	for (i = 0; i < names->len; i++)
	{
		g_autofree gchar *path = g_build_filename(dir_path, g_ptr_array_index(names, i), NULL);
		g_autofree gchar *notice = NULL;
		g_autoptr(GError) error = NULL;
		LatticeTheme *theme;
		gboolean placed;

		theme = load_file(path, &notice, &error);
		if (theme == NULL)
		{
			g_warning("Skipping theme: %s", error->message);
			continue;
		}
		if (notice != NULL)
			g_warning("Theme %s: %s", path, notice);
		theme->user = user;
		placed = FALSE;
		for (j = 0; j < out->len; j++)
		{
			if (g_strcmp0(lattice_theme_get_nick(g_ptr_array_index(out, j)), theme->nick) == 0)
			{
				if (user)
				{
					g_object_unref(g_ptr_array_index(out, j));
					out->pdata[j] = theme;
				}
				else
					g_object_unref(theme);
				placed = TRUE;
				break;
			}
		}
		if (!placed)
			g_ptr_array_add(out, theme);
	}
}

/**
 * lattice_theme_get_shipped_dirs:
 *
 * Where the themes shipped with lattice are looked for, in order:
 * `$(DATADIR)/lattice/themes` (the install), each
 * `$XDG_DATA_DIRS/lattice/themes`, and in an uninstalled build the
 * source tree's `data/themes`.
 *
 * Returns: (transfer full) (array zero-terminated=1): the directories
 */
gchar **
lattice_theme_get_shipped_dirs(void)
{
	GPtrArray *dirs = g_ptr_array_new();
#ifndef G_OS_WIN32
	const gchar * const *system = g_get_system_data_dirs();
	guint i;
#endif

	g_ptr_array_add(dirs, lattice_file_installed_dir_internal("themes"));
#ifndef G_OS_WIN32
	/* C:\\ProgramData, the first of them on Windows, is open to every user */
	for (i = 0; system != NULL && system[i] != NULL; i++)
		g_ptr_array_add(dirs, g_build_filename(system[i], "lattice", "themes", NULL));
#endif
#ifdef LATTICE_DEV_THEMES_DIR
	g_ptr_array_add(dirs, g_strdup(LATTICE_DEV_THEMES_DIR));
#endif
	g_ptr_array_add(dirs, NULL);
	return (gchar **)g_ptr_array_free(dirs, FALSE);
}

/* lattice_theme_is_reserved_internal: see lattice-theme-private.h */
gboolean
lattice_theme_is_reserved_internal(
	const gchar *nick
){
	static const gchar * const extensions[] = { ".css", ".json" };
	g_auto(GStrv) shipped = lattice_theme_get_shipped_dirs();
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(builtin); i++)
	{
		if (g_strcmp0(builtin[i].nick, nick) == 0)
			return TRUE;
	}
	for (i = 0; shipped[i] != NULL; i++)
	{
		for (j = 0; j < G_N_ELEMENTS(extensions); j++)
		{
			g_autofree gchar *name = g_strconcat(nick, extensions[j], NULL);
			g_autofree gchar *path = g_build_filename(shipped[i], name, NULL);

			if (g_file_test(path, G_FILE_TEST_EXISTS))
				return TRUE;
		}
	}
	return FALSE;
}

/*
 * collect_themes:
 *
 * Built-in themes, then the shipped ones (data/themes, installed), then
 * valid user themes sorted by nick; a user theme whose nick matches
 * replaces it.  Internal: returns a GPtrArray that owns its elements.
 */
static GPtrArray *
collect_themes(
	const gchar *user_dir
){
	g_autofree gchar *dir_path = NULL;
	g_auto(GStrv) shipped = NULL;
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < G_N_ELEMENTS(builtin); i++)
		g_ptr_array_add(out, theme_from_palette(&builtin[i]));
	shipped = lattice_theme_get_shipped_dirs();
	for (i = 0; shipped[i] != NULL; i++)
		add_dir(out, shipped[i], FALSE);
	dir_path = (user_dir != NULL) ? g_strdup(user_dir) : lattice_theme_get_user_dir();
	add_dir(out, dir_path, TRUE);
	return out;
}

/**
 * lattice_theme_list:
 * @user_dir: (nullable): directory of user `.css` and `.json` themes, or
 *   %NULL for lattice_theme_get_user_dir()
 *
 * Lists built-in themes followed by valid user themes sorted by nick.  A
 * user theme whose nick matches a built-in replaces it.  Unreadable or
 * invalid files are skipped with a warning.
 *
 * A #GListModel rather than an array: it binds directly to list widgets
 * and has unambiguous ownership for language bindings.
 *
 * Returns: (transfer full): a #GListModel of #LatticeTheme
 */
GListModel *
lattice_theme_list(
	const gchar *user_dir
){
	g_autoptr(GPtrArray) all = NULL;
	GListStore *store;

	all = collect_themes(user_dir);
	store = g_list_store_new(LATTICE_TYPE_THEME);
	g_list_store_splice(store, 0, 0, all->pdata, all->len);
	return G_LIST_MODEL(store);
}

/**
 * lattice_theme_lookup:
 * @nick: a theme nick
 * @user_dir: (nullable): user theme directory, or %NULL for the default
 *
 * Returns: (transfer full) (nullable): the theme, or %NULL if unknown
 */
LatticeTheme *
lattice_theme_lookup(
	const gchar *nick,
	const gchar *user_dir
){
	g_autoptr(GPtrArray) all = NULL;
	guint i;

	g_return_val_if_fail(nick != NULL, NULL);
	all = collect_themes(user_dir);
	for (i = 0; i < all->len; i++)
	{
		LatticeTheme *t = g_ptr_array_index(all, i);

		if (g_strcmp0(t->nick, nick) == 0)
			return g_object_ref(t);
	}
	return NULL;
}

/**
 * lattice_theme_get_nick:
 * @self: a #LatticeTheme
 *
 * Returns: (transfer none): the nick
 */
const gchar *
lattice_theme_get_nick(
	LatticeTheme *self
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	return self->nick;
}

/**
 * lattice_theme_get_label:
 * @self: a #LatticeTheme
 *
 * Returns: (transfer none): the human-readable name
 */
const gchar *
lattice_theme_get_label(
	LatticeTheme *self
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	return self->label;
}

/**
 * lattice_theme_get_variant:
 * @self: a #LatticeTheme
 *
 * Returns: the #LatticeThemeVariant
 */
LatticeThemeVariant
lattice_theme_get_variant(
	LatticeTheme *self
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), LATTICE_THEME_VARIANT_SYSTEM);
	return self->variant;
}

/**
 * lattice_theme_is_user_theme:
 * @self: a #LatticeTheme
 *
 * Whether the theme comes from the user's theme folder, so that
 * lattice_app_remove_theme_async() can remove it.  Built-in themes and
 * those shipped with lattice cannot be removed.
 *
 * Returns: %TRUE for a user theme
 */
gboolean
lattice_theme_is_user_theme(
	LatticeTheme *self
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), FALSE);
	return self->user;
}

/**
 * lattice_theme_get_css:
 * @self: a #LatticeTheme
 *
 * Returns: (transfer none): the palette CSS for GTK (empty for "system")
 */
const gchar *
lattice_theme_get_css(
	LatticeTheme *self
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	return self->css;
}

/**
 * lattice_theme_get_color:
 * @self: a #LatticeTheme
 * @name: a colour name such as "view_bg_color"
 *
 * Returns: (transfer none) (nullable): "#rrggbb", or %NULL if undefined
 */
const gchar *
lattice_theme_get_color(
	LatticeTheme *self,
	const gchar  *name
){
	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	g_return_val_if_fail(name != NULL, NULL);
	return g_hash_table_lookup(self->colors, name);
}

/**
 * lattice_theme_get_rgb:
 * @self: a #LatticeTheme
 * @name: a colour name
 * @red: (out): red component
 * @green: (out): green component
 * @blue: (out): blue component
 *
 * Returns: %TRUE if the colour is defined
 */
gboolean
lattice_theme_get_rgb(
	LatticeTheme *self,
	const gchar  *name,
	guint8       *red,
	guint8       *green,
	guint8       *blue
){
	const gchar *hex;
	guint32 v;

	g_return_val_if_fail(red != NULL && green != NULL && blue != NULL, FALSE);
	hex = lattice_theme_get_color(self, name);
	if (hex == NULL)
		return FALSE;
	v = (guint32)g_ascii_strtoull(hex + 1, NULL, 16);
	*red = (guint8)((v >> 16) & 0xff);
	*green = (guint8)((v >> 8) & 0xff);
	*blue = (guint8)(v & 0xff);
	return TRUE;
}

/**
 * lattice_theme_get_missing_colors:
 * @self: a #LatticeTheme
 *
 * Returns: (transfer full) (array zero-terminated=1): required colours the
 *   theme does not define (empty when complete)
 */
gchar **
lattice_theme_get_missing_colors(
	LatticeTheme *self
){
	GPtrArray *missing;
	guint i;

	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	missing = g_ptr_array_new();
	for (i = 0; required_colors[i] != NULL; i++)
	{
		if (!g_hash_table_contains(self->colors, required_colors[i]))
			g_ptr_array_add(missing, g_strdup(required_colors[i]));
	}
	g_ptr_array_add(missing, NULL);
	return (gchar **)g_ptr_array_free(missing, FALSE);
}

/**
 * lattice_theme_get_required_colors:
 *
 * Returns: (transfer none) (array zero-terminated=1): the colour names a
 *   complete palette defines
 */
const gchar * const *
lattice_theme_get_required_colors(void)
{
	return required_colors;
}

/**
 * lattice_theme_get_structure_css:
 *
 * Returns: (transfer none): CSS for lattice's own widgets, written in
 *   terms of named colours only
 */
const gchar *
lattice_theme_get_structure_css(void)
{
	return structure_css;
}

/* ── fonts (ui.font, ui.monospace_font) ──────────────────────────────── */

/**
 * lattice_theme_split_font:
 * @font: (nullable): a value of ui.font or ui.monospace_font
 * @family: (out) (optional) (nullable) (transfer full): the family, or %NULL
 * @size: (out) (optional): the size in points, or 0
 *
 * "Inter 11" is the family "Inter" at 11, "JetBrains Mono" has no size and
 * "11" no family.  All but the size is the family: "Arial Black" and "Segoe
 * UI Semibold" are families of their own on Windows, where Pango's parser
 * reads "Black" as a weight of "Arial".  The family may hold letters,
 * digits, spaces and - _ . ' + & only, so it can be quoted into CSS as it
 * is; anything else is no family.
 *
 * Returns: whether @font names a family or a size
 */
gboolean
lattice_theme_split_font(
	const gchar  *font,
	gchar       **family,
	gdouble      *size
){
	g_autofree gchar *clean = NULL;
	gchar *last;
	gchar *end;
	const gchar *p;
	gdouble value;
	gdouble points;

	points = 0.0;
	if (family != NULL)
		*family = NULL;
	if (size != NULL)
		*size = 0.0;
	if (font == NULL || !g_utf8_validate(font, -1, NULL) || strlen(font) > 128)
		return FALSE;
	clean = g_strstrip(g_strdup(font));
	if (*clean == '\0')
		return FALSE;
	/* the last word is the size, also when it is the only one ("14": the
	 * desktop's font, larger); the 3 of "Source Sans 3" is none */
	last = strrchr(clean, ' ');
	last = last != NULL ? last + 1 : clean;
	value = g_ascii_strtod(last, &end);
	if (*end == '\0' && end != last)
	{
		if (value >= 4.0 && value <= 96.0)
		{
			points = value;
			*last = '\0';
			g_strchomp(clean);
		}
		else if (last == clean)
			return FALSE;
	}
	for (p = clean; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (!g_unichar_isalnum(c) && strchr(" -_.'+&", (gchar)c) == NULL)
			return FALSE;
	}
	if (size != NULL)
		*size = points;
	if (family != NULL && *clean != '\0')
		*family = g_steal_pointer(&clean);
	return TRUE;
}

/**
 * lattice_theme_get_font_css:
 * @font: (nullable): ui.font, a Pango-style "Family Size" ("Inter 11")
 * @monospace_font: (nullable): ui.monospace_font ("JetBrains Mono 10")
 *
 * The CSS that applies the two font options to the GTK frontend: the
 * window's font (inherited by everything in it) and the monospace
 * family for code and keys.  An empty option emits no rule at all, so
 * "follow the desktop" stays exactly that; a value that is not a plain
 * family name (quotes, braces, semicolons...) is ignored rather than
 * pasted into CSS.
 *
 * Returns: (transfer full): the CSS, possibly empty
 */
gchar *
lattice_theme_get_font_css(
	const gchar *font,
	const gchar *monospace_font
){
	GString *css;
	g_autofree gchar *family = NULL;
	g_autofree gchar *mono = NULL;
	gdouble size;
	gdouble mono_size;
	gchar number[G_ASCII_DTOSTR_BUF_SIZE];

	css = g_string_new(NULL);
	if (lattice_theme_split_font(font, &family, &size))
	{
		g_string_append(css, "window {");
		if (family != NULL)
			g_string_append_printf(css, " font-family: \"%s\";", family);
		if (size > 0.0)
			g_string_append_printf(css, " font-size: %spt;", g_ascii_formatd(number, sizeof number, "%g", size));
		g_string_append(css, " }\n");
	}
	if (lattice_theme_split_font(monospace_font, &mono, &mono_size) && (mono != NULL || mono_size > 0.0))
	{
		g_string_append(css, ".monospace, .lattice-recovery-key, .lattice-code {");
		if (mono != NULL)
			g_string_append_printf(css, " font-family: \"%s\";", mono);
		if (mono_size > 0.0)
			g_string_append_printf(css, " font-size: %spt;", g_ascii_formatd(number, sizeof number, "%g", mono_size));
		g_string_append(css, " }\n");
	}
	return g_string_free(css, FALSE);
}

/* ── code colours ────────────────────────────────────────────────────── */

/* Each code token: the theme's own colour name, else where it comes from. */
static const struct
{
	const gchar *name;
	const gchar *fallback;
} code_colors[LATTICE_CODE_TOKEN_COUNT] = {
	[LATTICE_CODE_TOKEN_KEYWORD]  = { "lattice_code_keyword", "accent_color" },
	[LATTICE_CODE_TOKEN_TYPE]     = { "lattice_code_type", "warning_color" },
	[LATTICE_CODE_TOKEN_FUNCTION] = { "lattice_code_function", "lattice_link" },
	[LATTICE_CODE_TOKEN_STRING]   = { "lattice_code_string", "success_color" },
	[LATTICE_CODE_TOKEN_NUMBER]   = { "lattice_code_number", "destructive_color" },
	[LATTICE_CODE_TOKEN_CONSTANT] = { "lattice_code_constant", "destructive_color" },
	[LATTICE_CODE_TOKEN_COMMENT]  = { "lattice_code_comment", NULL },
	[LATTICE_CODE_TOKEN_PREPROC]  = { "lattice_code_preproc", "accent_color" },
};

/**
 * lattice_theme_get_code_color:
 * @self: a #LatticeTheme
 * @token: a #LatticeCodeToken
 *
 * The colour of a kind of code token: the theme's `lattice_code_keyword`,
 * `_type`, `_function`, `_string`, `_number`, `_constant`, `_comment` or
 * `_preproc` when it defines it, else from its palette (keywords and
 * preprocessor lines the accent, types the warning colour, functions the
 * link colour, strings the success colour, numbers and constants the
 * destructive colour, comments the text colour halfway to the
 * background).
 *
 * Returns: (transfer full) (nullable): "#rrggbb", or %NULL (no colour)
 */
gchar *
lattice_theme_get_code_color(
	LatticeTheme *self,
	guint         token
){
	const gchar *own;
	guint8 fr, fg, fb, br, bg, bb;

	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	if (token <= LATTICE_CODE_TOKEN_NONE || token >= LATTICE_CODE_TOKEN_COUNT)
		return NULL;
	own = lattice_theme_get_color(self, code_colors[token].name);
	if (own != NULL)
		return g_strdup(own);
	if (code_colors[token].fallback != NULL)
		return g_strdup(lattice_theme_get_color(self, code_colors[token].fallback));
	/* comments: the text, dimmed toward the background */
	if (!lattice_theme_get_rgb(self, "window_fg_color", &fr, &fg, &fb) ||
	    !lattice_theme_get_rgb(self, "window_bg_color", &br, &bg, &bb))
		return NULL;
	return g_strdup_printf("#%02x%02x%02x", (fr + br) / 2, (fg + bg) / 2, (fb + bb) / 2);
}

/**
 * lattice_theme_get_code_colors:
 * @self: a #LatticeTheme
 *
 * Every code token's colour (lattice_theme_get_code_color()), from
 * %LATTICE_CODE_TOKEN_KEYWORD on in the enum's order, an empty string for
 * none: what lattice_render_style_set_code_colors() takes.
 *
 * Returns: (transfer full) (array zero-terminated=1): the colours
 */
gchar **
lattice_theme_get_code_colors(
	LatticeTheme *self
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	for (i = LATTICE_CODE_TOKEN_KEYWORD; i < LATTICE_CODE_TOKEN_COUNT; i++)
	{
		gchar *color = lattice_theme_get_code_color(self, i);

		g_ptr_array_add(out, color != NULL ? color : g_strdup(""));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── the web frontend's stylesheet ───────────────────────────────────── */

static void web_code_palette(GString *css, LatticeTheme *theme, const gchar *indent);

/*
 * web_palette:
 *
 * Appends every required colour of @theme as a CSS custom property,
 * `--window-bg-color: #242424;` (underscores become dashes).  A colour
 * the theme does not define (a partial user palette) is taken from
 * @fallback, so the web stylesheet never references an undefined
 * property.  Values are safe to paste: the theme parser keeps only
 * normalized `#rrggbb` colours, and the names come from required_colors[].
 */
static void
web_palette(
	GString      *css,
	LatticeTheme *theme,
	LatticeTheme *fallback,
	const gchar  *indent
){
	guint i;

	for (i = 0; required_colors[i] != NULL; i++)
	{
		const gchar *value;
		g_autofree gchar *name = g_strdup(required_colors[i]);

		value = g_hash_table_lookup(theme->colors, required_colors[i]);
		if (value == NULL && fallback != NULL)
			value = g_hash_table_lookup(fallback->colors, required_colors[i]);
		if (value == NULL)
			continue;
		g_strdelimit(name, "_", '-');
		g_string_append_printf(css, "%s--%s: %s;\n", indent, name, value);
	}
}

/* The built-in palette @nick ("light", "dark") as a theme. */
static LatticeTheme *
builtin_theme(
	const gchar *nick
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(builtin); i++)
	{
		if (g_strcmp0(builtin[i].nick, nick) == 0)
			return theme_from_palette(&builtin[i]);
	}
	return NULL;
}

/*
 * web_code_palette:
 *
 * The code token colours of @theme as custom properties
 * (`--code-keyword`, `--code-string`, ...: lattice_theme_get_code_color()),
 * for the stylesheet's `.hl-*` classes (lattice-code-highlight.c).
 */
static void
web_code_palette(
	GString      *css,
	LatticeTheme *theme,
	const gchar  *indent
){
	static const gchar * const names[LATTICE_CODE_TOKEN_COUNT] = {
		NULL, "keyword", "type", "function", "string", "number", "constant", "comment", "preproc"
	};
	guint i;

	for (i = LATTICE_CODE_TOKEN_KEYWORD; i < LATTICE_CODE_TOKEN_COUNT; i++)
	{
		g_autofree gchar *color = lattice_theme_get_code_color(theme, i);

		if (color != NULL && *color == '#')
			g_string_append_printf(css, "%s--code-%s: %s;\n", indent, names[i], color);
	}
}

/**
 * lattice_theme_get_web_css:
 * @self: a #LatticeTheme
 * @font: (nullable): ui.font, a Pango-style "Family Size" ("Inter 11")
 * @monospace_font: (nullable): ui.monospace_font ("JetBrains Mono 10")
 *
 * The palette of @self for a browser: one CSS custom property per
 * required colour (`--window-bg-color`, `--accent-color`, ...) on
 * `:root`, with `color-scheme` set from the variant.  The "system" theme
 * follows the browser instead: the light palette, and the dark one
 * inside `@media (prefers-color-scheme: dark)`.  Colours a partial user
 * palette leaves out come from the built-in light or dark palette of its
 * variant.  The fonts are applied like lattice_theme_get_font_css()
 * does for GTK (to `body` and to `code, pre`); an empty or unsafe value
 * emits no rule.
 *
 * The web frontend's stylesheet is written in these properties only, so
 * the same theme colours GTK, the terminal and the browser.
 *
 * Returns: (transfer full): the CSS
 */
gchar *
lattice_theme_get_web_css(
	LatticeTheme *self,
	const gchar  *font,
	const gchar  *monospace_font
){
	GString *css;
	g_autoptr(LatticeTheme) light = NULL;
	g_autoptr(LatticeTheme) dark = NULL;
	g_autofree gchar *family = NULL;
	g_autofree gchar *mono = NULL;
	gdouble size;
	gdouble mono_size;
	gchar number[G_ASCII_DTOSTR_BUF_SIZE];

	g_return_val_if_fail(LATTICE_IS_THEME(self), NULL);
	css = g_string_new("/* generated by lattice_theme_get_web_css() */\n");
	light = builtin_theme("light");
	dark = builtin_theme("dark");

	/* the palette: system follows the browser, the others are fixed */
	if (self->variant == LATTICE_THEME_VARIANT_SYSTEM)
	{
		g_string_append(css, ":root {\n\tcolor-scheme: light dark;\n");
		web_palette(css, light, NULL, "\t");
		web_code_palette(css, light, "\t");
		g_string_append(css, "}\n@media (prefers-color-scheme: dark) {\n\t:root {\n");
		web_palette(css, dark, NULL, "\t\t");
		web_code_palette(css, dark, "\t\t");
		g_string_append(css, "\t}\n}\n");
	}
	else
	{
		gboolean is_light = (self->variant == LATTICE_THEME_VARIANT_LIGHT);

		g_string_append_printf(css, ":root {\n\tcolor-scheme: %s;\n", is_light ? "light" : "dark");
		web_palette(css, self, is_light ? light : dark, "\t");
		web_code_palette(css, self, "\t");
		g_string_append(css, "}\n");
	}

	/* the fonts, only when set to a plain family name */
	if (lattice_theme_split_font(font, &family, &size))
	{
		g_string_append(css, "body {");
		if (family != NULL)
			g_string_append_printf(css, " font-family: \"%s\";", family);
		if (size > 0.0)
			g_string_append_printf(css, " font-size: %spt;", g_ascii_formatd(number, sizeof number, "%g", size));
		g_string_append(css, " }\n");
	}
	if (lattice_theme_split_font(monospace_font, &mono, &mono_size) && (mono != NULL || mono_size > 0.0))
	{
		g_string_append(css, "code, pre, kbd {");
		if (mono != NULL)
			g_string_append_printf(css, " font-family: \"%s\";", mono);
		if (mono_size > 0.0)
			g_string_append_printf(css, " font-size: %spt;", g_ascii_formatd(number, sizeof number, "%g", mono_size));
		g_string_append(css, " }\n");
	}
	return g_string_free(css, FALSE);
}
