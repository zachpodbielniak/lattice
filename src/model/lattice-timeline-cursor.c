/* lattice-timeline-cursor.c - moving through messages by key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The rules of the message cursor (j, k, g g, G in the modal key maps),
 * the same in every frontend.  A frontend keeps the selected message's
 * key, never a position or a row: rows are recycled and history is added
 * above them.  Drawing the selection and bringing it on screen is the
 * frontend's.
 */

#include "lattice.h"

#include <string.h>

/**
 * lattice_timeline_cursor_key:
 * @item: a #LatticeTimelineItem
 *
 * What a selection of @item is kept as: its event id, or its transaction
 * id while it is being sent.
 *
 * Returns: (transfer none) (nullable): the key
 */
const gchar *
lattice_timeline_cursor_key(
	LatticeTimelineItem *item
){
	const gchar *id;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), NULL);
	id = lattice_timeline_item_get_event_id(item);
	return id != NULL ? id : lattice_timeline_item_get_txn_id(item);
}

/**
 * lattice_timeline_cursor_accepts:
 * @item: a #LatticeTimelineItem
 *
 * Whether the cursor stops on @item: not on a day divider, the unread
 * marker, a state change or a security notice.
 *
 * Returns: %TRUE for a message
 */
gboolean
lattice_timeline_cursor_accepts(
	LatticeTimelineItem *item
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), FALSE);
	if (lattice_timeline_item_is_virtual(item) || lattice_timeline_cursor_key(item) == NULL)
		return FALSE;
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER:
	case LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER:
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
	case LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING:
		return FALSE;
	default:
		return TRUE;
	}
}

/**
 * lattice_timeline_cursor_find:
 * @timeline: a list of #LatticeTimelineItem
 * @key: (nullable): an event id or a transaction id
 *
 * Finds a selected message again.  A message selected while it was being
 * sent is still found once the server gave it an event id.
 *
 * Returns: its position, or -1
 */
gint
lattice_timeline_cursor_find(
	GListModel  *timeline,
	const gchar *key
){
	guint i;

	g_return_val_if_fail(G_IS_LIST_MODEL(timeline), -1);
	if (key == NULL)
		return -1;
	/* the newest first: the selection is usually near the end */
	for (i = g_list_model_get_n_items(timeline); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, i - 1);

		if (g_strcmp0(lattice_timeline_item_get_event_id(item), key) == 0 ||
		    g_strcmp0(lattice_timeline_item_get_txn_id(item), key) == 0)
			return (gint)(i - 1);
	}
	return -1;
}

/* The first message at or after @from going @dir, or -1. */
static gint
seek(
	GListModel *timeline,
	gint        from,
	gint        dir
){
	gint n = (gint)g_list_model_get_n_items(timeline);
	gint at;

	for (at = from; at >= 0 && at < n; at += dir)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, (guint)at);

		if (lattice_timeline_cursor_accepts(item))
			return at;
	}
	return -1;
}

/**
 * lattice_timeline_cursor_step:
 * @timeline: a list of #LatticeTimelineItem
 * @position: the selected position, or -1 for none
 * @reading: with nothing selected, where to start: the lowest message on
 *   screen (-1 for the newest)
 * @count: how many messages down (positive) or up (negative)
 *
 * Moves a selection, passing over what is no message and stopping at the
 * ends.  With nothing selected the first step selects the message being
 * read.
 *
 * Returns: the new position, or -1 when there is no message at all
 */
gint
lattice_timeline_cursor_step(
	GListModel *timeline,
	gint        position,
	gint        reading,
	gint        count
){
	gint n;
	gint dir = count >= 0 ? 1 : -1;
	guint left = count >= 0 ? (guint)count : 0u - (guint)count;

	g_return_val_if_fail(G_IS_LIST_MODEL(timeline), -1);
	n = (gint)g_list_model_get_n_items(timeline);
	if (n == 0)
		return -1;
	if (position < 0 || position >= n)
	{
		gint from = reading < 0 ? n - 1 : MIN(reading, n - 1);

		position = seek(timeline, from, dir);
		if (position < 0)
			position = seek(timeline, from, -dir);
		if (position < 0)
			return -1;
		left = left > 0 ? left - 1 : 0;
	}
	for (; left > 0; left--)
	{
		gint next = seek(timeline, position + dir, dir);

		if (next < 0)
			break;
		position = next;
	}
	return position;
}

/**
 * lattice_timeline_cursor_end:
 * @timeline: a list of #LatticeTimelineItem
 * @newest: the newest message instead of the oldest loaded
 *
 * Returns: the position of the first or the last message, or -1
 */
gint
lattice_timeline_cursor_end(
	GListModel *timeline,
	gboolean    newest
){
	g_return_val_if_fail(G_IS_LIST_MODEL(timeline), -1);
	return newest ? seek(timeline, (gint)g_list_model_get_n_items(timeline) - 1, -1) : seek(timeline, 0, 1);
}
