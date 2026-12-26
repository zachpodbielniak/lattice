/* lattice-game-deck.c - the mental-poker deck of one hand
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A fair deck without a dealer, over matrix-glib's SRA cipher
 * (MatrixGameSraKey; docs/games/index.org has the protocol):
 *
 *   shuffle  each participant in turn encrypts every card with a deck
 *            key and permutes the deck: {"hand", "deck": [52]}
 *   lock     each participant in turn swaps that layer for a fresh key
 *            per position: {"hand", "deck": [52]}
 *   keys     a participant releases position keys the game asks for:
 *            {"hand", "keys": {"<pos>": "<secret>", ...}}
 *   audit    after the hand, every key: {"hand", "deck_key", "keys": [52]};
 *            every client re-checks that participant's shuffle and lock
 *   void     a participant whose client cannot go on (a bad deck, lost
 *            keys): the hand is abandoned and the bets go back
 *
 * The final deck is the last lock.  A face-up position opens once every
 * participant released its key; a position dealt to one seat opens for
 * that seat alone, once everyone else's key is in.
 *
 * The SRA work runs on worker threads (lattice_game_compute_internal()):
 * a 52-card shuffle and lock cost a few hundred milliseconds.  Results
 * that every client must agree on (opened cards, audit verdicts) are
 * cached under a digest of their inputs, so a replay never reuses a
 * value computed from different data.
 *
 * This client's keys (the deck key and the 52 position keys of each
 * hand it deals in) are its secrets: kept in memory, wiped on free, and
 * lost if lattice (or its daemon, which shares them with its clients)
 * restarts mid-hand (the hand can then only be voided).
 */

#include "lattice.h"
#include "game/lattice-game-deck-private.h"
#include "matrix-glib.h"

#include <string.h>

#define N_CARDS LATTICE_CARD_DECK_SIZE

/* ── Secrets ─────────────────────────────────────────────────────────── */

typedef struct
{
	MatrixGameSraKey *deck_key;
	MatrixGameSraKey *pos_keys[N_CARDS];
	gboolean          working;   /* a shuffle or lock of ours is running */
} HandSecrets;

typedef struct
{
	GHashTable *hands;   /* GUINT_TO_POINTER(hand) -> HandSecrets */
} CardSecrets;

static void
hand_secrets_free(
	gpointer data
){
	HandSecrets *h;
	guint i;

	h = data;
	g_clear_object(&h->deck_key);
	for (i = 0; i < N_CARDS; i++)
		g_clear_object(&h->pos_keys[i]);
	g_free(h);
}

static void
card_secrets_free(
	gpointer data
){
	CardSecrets *s;

	s = data;
	g_hash_table_unref(s->hands);
	g_free(s);
}

void
lattice_deck_secrets_free(
	gpointer secrets
){
	card_secrets_free(secrets);
}

/* @key's secret in @object under @name; nothing for no key. */
static void
key_to_json(
	JsonObject       *object,
	const gchar      *name,
	MatrixGameSraKey *key
){
	gchar *text = key != NULL ? matrix_game_sra_key_export_secret(key) : NULL;

	if (text == NULL)
		return;
	json_object_set_string_member(object, name, text);
	matrix_secure_free_string(text);
}

static MatrixGameSraKey *
key_from_json(
	JsonObject  *object,
	const gchar *name
){
	const gchar *text = lattice_game_json_string(object, name, LATTICE_DECK_MAX_ELEMENT);

	return text != NULL ? matrix_game_sra_key_new_from_secret(text, NULL) : NULL;
}

/* {"<hand>": {"deck": key, "0": key, ... "51": key}} */
JsonObject *
lattice_deck_secrets_dup(
	gpointer secrets
){
	CardSecrets *s = secrets;
	JsonObject *object = json_object_new();
	GHashTableIter it;
	gpointer hand;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&it, s->hands);
	while (g_hash_table_iter_next(&it, &hand, &value))
	{
		HandSecrets *h = value;
		JsonObject *o = json_object_new();
		g_autofree gchar *name = g_strdup_printf("%u", GPOINTER_TO_UINT(hand));

		key_to_json(o, "deck", h->deck_key);
		for (i = 0; i < N_CARDS; i++)
		{
			gchar position[8];

			g_snprintf(position, sizeof position, "%u", i);
			key_to_json(o, position, h->pos_keys[i]);
		}
		json_object_set_object_member(object, name, o);
	}
	return object;
}

gpointer
lattice_deck_secrets_read(
	JsonObject *object
){
	CardSecrets *s = g_new0(CardSecrets, 1);
	g_autoptr(GList) hands = json_object_get_members(object);
	GList *l;
	guint i;

	s->hands = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, hand_secrets_free);
	for (l = hands; l != NULL; l = l->next)
	{
		JsonNode *node = json_object_get_member(object, l->data);
		guint64 hand;
		HandSecrets *h;

		if (!JSON_NODE_HOLDS_OBJECT(node) || !g_ascii_string_to_unsigned(l->data, 10, 0, G_MAXINT, &hand, NULL))
			continue;
		h = g_new0(HandSecrets, 1);
		h->deck_key = key_from_json(json_node_get_object(node), "deck");
		for (i = 0; i < N_CARDS; i++)
		{
			gchar position[8];

			g_snprintf(position, sizeof position, "%u", i);
			h->pos_keys[i] = key_from_json(json_node_get_object(node), position);
		}
		g_hash_table_replace(s->hands, GUINT_TO_POINTER((guint)hand), h);
	}
	return s;
}

static CardSecrets *
secrets_get(
	LatticeGame *game
){
	CardSecrets *s;

	s = lattice_game_get_secrets_internal(game);
	if (s == NULL)
	{
		s = g_new0(CardSecrets, 1);
		s->hands = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, hand_secrets_free);
		lattice_game_set_secrets_internal(game, s, card_secrets_free);
	}
	return s;
}

static HandSecrets *
hand_secrets(
	LatticeGame *game,
	guint        hand,
	gboolean     create
){
	CardSecrets *s;
	HandSecrets *h;

	s = secrets_get(game);
	h = g_hash_table_lookup(s->hands, GUINT_TO_POINTER(hand));
	if (h == NULL && create)
	{
		h = g_new0(HandSecrets, 1);
		g_hash_table_insert(s->hands, GUINT_TO_POINTER(hand), h);
	}
	return h;
}

/* ── State ───────────────────────────────────────────────────────────── */

void
lattice_deck_init(
	LatticeDeck *deck,
	guint        hand,
	const guint *seats,
	guint        n
){
	guint i;

	lattice_deck_clear(deck);
	deck->hand = hand;
	deck->n = MIN(n, LATTICE_GAME_MAX_PLAYERS);
	for (i = 0; i < deck->n; i++)
		deck->seats[i] = seats[i];
	for (i = 0; i < N_CARDS; i++)
		deck->owner[i] = -1;
}

void
lattice_deck_clear(
	LatticeDeck *deck
){
	guint i;
	guint j;

	for (i = 0; i < 2 * LATTICE_GAME_MAX_PLAYERS; i++)
		g_strfreev(deck->decks[i]);
	for (i = 0; i < N_CARDS; i++)
		for (j = 0; j < LATTICE_GAME_MAX_PLAYERS; j++)
			g_free(deck->keys[i][j]);
	for (j = 0; j < LATTICE_GAME_MAX_PLAYERS; j++)
	{
		g_free(deck->audit_deck_key[j]);
		g_strfreev(deck->audit_keys[j]);
		g_free(deck->session[j]);
	}
	memset(deck, 0, sizeof(*deck));
}

gboolean
lattice_deck_ready(
	const LatticeDeck *deck
){
	return deck->n > 0 && deck->stage == 2 * deck->n;
}

gint
lattice_deck_participant(
	const LatticeDeck *deck,
	guint              seat
){
	guint i;

	for (i = 0; i < deck->n; i++)
		if (deck->seats[i] == seat)
			return (gint)i;
	return -1;
}

gint
lattice_deck_deal(
	LatticeDeck    *deck,
	LatticeDeckPos  vis,
	gint            owner
){
	gint pos;

	if (deck->next >= N_CARDS)
		return -1;
	pos = (gint)deck->next++;
	deck->vis[pos] = vis;
	deck->owner[pos] = vis == LATTICE_DECK_POS_PRIVATE ? owner : -1;
	return pos;
}

void
lattice_deck_open(
	LatticeDeck *deck,
	guint        pos
){
	if (pos < N_CARDS && deck->vis[pos] != LATTICE_DECK_POS_UNUSED)
		deck->vis[pos] = LATTICE_DECK_POS_PUBLIC;
}

/* Whether participant @i still owes a key for @pos. */
static gboolean
needs_key(
	const LatticeDeck *deck,
	guint              pos,
	guint              i
){
	if (deck->keys[pos][i] != NULL)
		return FALSE;
	switch (deck->vis[pos])
	{
	case LATTICE_DECK_POS_PUBLIC:
		return TRUE;
	case LATTICE_DECK_POS_PRIVATE:
		return deck->owner[pos] != (gint)deck->seats[i];
	case LATTICE_DECK_POS_UNUSED:
	case LATTICE_DECK_POS_HIDDEN:
	default:
		return FALSE;
	}
}

gboolean
lattice_deck_keys_complete(
	const LatticeDeck *deck,
	guint              pos
){
	guint i;

	if (pos >= N_CARDS || !lattice_deck_ready(deck))
		return FALSE;
	for (i = 0; i < deck->n; i++)
		if (needs_key(deck, pos, i))
			return FALSE;
	return TRUE;
}

gboolean
lattice_deck_all_keys_in(
	const LatticeDeck *deck
){
	guint pos;

	for (pos = 0; pos < deck->next; pos++)
		if (!lattice_deck_keys_complete(deck, pos))
			return FALSE;
	return TRUE;
}

gint
lattice_deck_waiting_on(
	const LatticeDeck *deck
){
	guint pos;
	guint i;

	if (!lattice_deck_ready(deck))
		return deck->n > 0 ? (gint)deck->seats[deck->stage % deck->n] : -1;
	for (pos = 0; pos < deck->next; pos++)
		for (i = 0; i < deck->n; i++)
			if (needs_key(deck, pos, i))
				return (gint)deck->seats[i];
	return -1;
}

/* ── Applying actions ────────────────────────────────────────────────── */

/* A list of exactly 52 element-shaped strings, or NULL. */
static gchar **
read_deck(
	JsonObject  *content,
	const gchar *member
){
	JsonArray *array;
	gchar **out;
	guint i;

	array = lattice_game_json_array(content, member, N_CARDS);
	if (array == NULL || json_array_get_length(array) != N_CARDS)
		return NULL;
	out = g_new0(gchar *, N_CARDS + 1);
	for (i = 0; i < N_CARDS; i++)
	{
		JsonNode *node;
		const gchar *v;

		node = json_array_get_element(array, i);
		if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
			goto bad;
		v = json_node_get_string(node);
		if (v == NULL || *v == '\0' || strnlen(v, LATTICE_DECK_MAX_ELEMENT + 1) > LATTICE_DECK_MAX_ELEMENT)
			goto bad;
		out[i] = g_strdup(v);
	}
	return out;

bad:
	g_strfreev(out);
	return NULL;
}

static LatticeGameApply
apply_keys(
	LatticeDeck *deck,
	guint        i,
	JsonObject  *content
){
	JsonNode *node;
	JsonObject *keys;
	g_autoptr(GList) members = NULL;
	GList *l;
	gchar *taken[N_CARDS];
	guint pos;

	if (!lattice_deck_ready(deck) || !json_object_has_member(content, "keys"))
		return LATTICE_GAME_APPLY_REJECT;
	node = json_object_get_member(content, "keys");
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return LATTICE_GAME_APPLY_REJECT;
	keys = json_node_get_object(node);
	if (json_object_get_size(keys) == 0 || json_object_get_size(keys) > N_CARDS)
		return LATTICE_GAME_APPLY_REJECT;

	/* all or nothing: every key must be owed and well-formed */
	memset(taken, 0, sizeof(taken));
	members = json_object_get_members(keys);
	for (l = members; l != NULL; l = l->next)
	{
		const gchar *secret;
		guint64 p;

		if (!g_ascii_string_to_unsigned(l->data, 10, 0, N_CARDS - 1, &p, NULL)
		    || !needs_key(deck, (guint)p, i) || taken[p] != NULL)
			goto reject;
		secret = lattice_game_json_string(keys, l->data, LATTICE_DECK_MAX_ELEMENT);
		if (secret == NULL || *secret == '\0')
			goto reject;
		taken[p] = (gchar *)secret;
	}
	for (pos = 0; pos < N_CARDS; pos++)
		if (taken[pos] != NULL)
			deck->keys[pos][i] = g_strdup(taken[pos]);
	return LATTICE_GAME_APPLY_ACCEPT;

reject:
	return LATTICE_GAME_APPLY_REJECT;
}

static LatticeGameApply
apply_audit(
	LatticeDeck *deck,
	guint        i,
	JsonObject  *content
){
	const gchar *deck_key;
	gchar **keys;

	if (!lattice_deck_ready(deck) || deck->audited[i])
		return LATTICE_GAME_APPLY_REJECT;
	deck_key = lattice_game_json_string(content, "deck_key", LATTICE_DECK_MAX_ELEMENT);
	keys = read_deck(content, "keys");
	if (deck_key == NULL || keys == NULL)
	{
		g_strfreev(keys);
		return LATTICE_GAME_APPLY_REJECT;
	}
	deck->audit_deck_key[i] = g_strdup(deck_key);
	deck->audit_keys[i] = keys;
	deck->audited[i] = TRUE;
	return LATTICE_GAME_APPLY_ACCEPT;
}

LatticeGameApply
lattice_deck_apply(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	guint hand;
	gint i;

	i = lattice_deck_participant(deck, seat);
	if (i < 0 || deck->void_)
		return LATTICE_GAME_APPLY_REJECT;
	if (!lattice_game_json_uint(content, "hand", G_MAXINT, &hand) || hand != deck->hand)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "shuffle") == 0 || g_strcmp0(action, "lock") == 0)
	{
		gboolean shuffling;
		gchar **cards;

		/* shuffles first, in participant order, then locks */
		shuffling = deck->stage < deck->n;
		if (lattice_deck_ready(deck) || shuffling != (g_strcmp0(action, "shuffle") == 0)
		    || deck->seats[deck->stage % deck->n] != seat)
			return LATTICE_GAME_APPLY_REJECT;
		cards = read_deck(content, "deck");
		if (cards == NULL)
			return LATTICE_GAME_APPLY_REJECT;
		if (shuffling)
			deck->session[deck->stage] = g_strdup(lattice_game_json_string(content, "session",
			                                                               LATTICE_GAME_MAX_SESSION));
		deck->decks[deck->stage++] = cards;
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "keys") == 0)
		return apply_keys(deck, (guint)i, content);
	if (g_strcmp0(action, "audit") == 0)
		return apply_audit(deck, (guint)i, content);
	return LATTICE_GAME_APPLY_REJECT;
}

/* ── Opening cards ───────────────────────────────────────────────────── */

typedef struct
{
	gchar  *element;
	gchar **secrets;          /* layers to remove (released keys) */
	MatrixGameSraKey *own;    /* this client's layer, or NULL */
} OpenJob;

static void
open_job_free(
	gpointer data
){
	OpenJob *job;
	guint i;

	job = data;
	g_free(job->element);
	for (i = 0; job->secrets != NULL && job->secrets[i] != NULL; i++)
		matrix_secure_free_string(job->secrets[i]);
	g_free(job->secrets);
	g_clear_object(&job->own);
	g_free(job);
}

/* Worker: removes every layer and reads the card. */
static gpointer
open_work(
	gpointer data,
	GError **error
){
	OpenJob *job;
	gchar *cur;
	guint i;
	guint card;
	gint *out;

	job = data;
	cur = g_strdup(job->element);
	for (i = 0; job->secrets[i] != NULL; i++)
	{
		g_autoptr(MatrixGameSraKey) key = NULL;
		gchar *next;

		key = matrix_game_sra_key_new_from_secret(job->secrets[i], error);
		if (key == NULL)
		{
			g_free(cur);
			return NULL;
		}
		next = matrix_game_sra_key_decrypt(key, cur, error);
		g_free(cur);
		if (next == NULL)
			return NULL;
		cur = next;
	}
	if (job->own != NULL)
	{
		gchar *next;

		next = matrix_game_sra_key_decrypt(job->own, cur, error);
		g_free(cur);
		if (next == NULL)
			return NULL;
		cur = next;
	}
	if (!matrix_game_sra_decode_card(cur, N_CARDS, &card, error))
	{
		g_free(cur);
		return NULL;
	}
	g_free(cur);
	out = g_new(gint, 1);
	*out = (gint)card;
	return out;
}

/*
 * open_key:
 *
 * The cache key of an opening: a digest of the element and the keys,
 * so different inputs never share a result.
 */
static gchar *
open_key(
	const gchar  *what,
	const gchar  *element,
	gchar       **secrets,
	guint         n
){
	GChecksum *sum;
	gchar *key;
	guint i;

	sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(sum, (const guchar *)element, -1);
	for (i = 0; i < n; i++)
	{
		g_checksum_update(sum, (const guchar *)"|", 1);
		g_checksum_update(sum, (const guchar *)secrets[i], -1);
	}
	key = g_strdup_printf("%s:%s", what, g_checksum_get_string(sum));
	g_checksum_free(sum);
	return key;
}

gint
lattice_deck_card(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        pos,
	gboolean    *out_pending,
	gboolean    *out_broken
){
	gchar *secrets[LATTICE_GAME_MAX_PLAYERS + 1];
	g_autofree gchar *key = NULL;
	const gchar *element;
	gpointer result;
	gboolean failed;
	guint i;

	if (out_pending != NULL)
		*out_pending = FALSE;
	if (out_broken != NULL)
		*out_broken = FALSE;
	if (pos >= N_CARDS || deck->vis[pos] != LATTICE_DECK_POS_PUBLIC || !lattice_deck_keys_complete(deck, pos))
		return LATTICE_CARD_NONE;

	element = deck->decks[2 * deck->n - 1][pos];
	for (i = 0; i < deck->n; i++)
		secrets[i] = deck->keys[pos][i];
	secrets[deck->n] = NULL;
	key = open_key("open", element, secrets, deck->n);
	if (lattice_game_cache_lookup_internal(game, key, &result, &failed))
	{
		if (failed)
		{
			if (out_broken != NULL)
				*out_broken = TRUE;
			return LATTICE_CARD_NONE;
		}
		return *(gint *)result;
	}

	{
		OpenJob *job;

		job = g_new0(OpenJob, 1);
		job->element = g_strdup(element);
		job->secrets = g_new0(gchar *, deck->n + 1);
		for (i = 0; i < deck->n; i++)
			job->secrets[i] = g_strdup(secrets[i]);
		lattice_game_compute_internal(game, key, open_work, job, open_job_free, g_free, NULL, NULL);
	}
	if (out_pending != NULL)
		*out_pending = TRUE;
	return LATTICE_CARD_NONE;
}

gint
lattice_deck_own_card(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        pos
){
	HandSecrets *mine;
	gchar *secrets[LATTICE_GAME_MAX_PLAYERS + 1];
	g_autofree gchar *key = NULL;
	const gchar *element;
	gpointer result;
	gboolean failed;
	gint own;
	gint me;
	guint i;
	guint n;

	own = lattice_game_get_own_seat(game);
	if (own < 0 || pos >= N_CARDS || !lattice_deck_ready(deck))
		return LATTICE_CARD_NONE;
	if (deck->vis[pos] == LATTICE_DECK_POS_PUBLIC)
		return lattice_deck_card(game, deck, pos, NULL, NULL);
	if (deck->vis[pos] != LATTICE_DECK_POS_PRIVATE || deck->owner[pos] != own || !lattice_deck_keys_complete(deck, pos))
		return LATTICE_CARD_NONE;
	me = lattice_deck_participant(deck, (guint)own);
	mine = hand_secrets(game, deck->hand, FALSE);
	if (me < 0 || mine == NULL || mine->pos_keys[pos] == NULL)
		return LATTICE_CARD_NONE;

	element = deck->decks[2 * deck->n - 1][pos];
	n = 0;
	for (i = 0; i < deck->n; i++)
		if ((gint)i != me)
			secrets[n++] = deck->keys[pos][i];
	secrets[n] = NULL;
	key = open_key("mine", element, secrets, n);
	if (lattice_game_cache_lookup_internal(game, key, &result, &failed))
		return failed ? LATTICE_CARD_NONE : *(gint *)result;

	{
		OpenJob *job;

		job = g_new0(OpenJob, 1);
		job->element = g_strdup(element);
		job->secrets = g_new0(gchar *, n + 1);
		for (i = 0; i < n; i++)
			job->secrets[i] = g_strdup(secrets[i]);
		job->own = g_object_ref(mine->pos_keys[pos]);
		lattice_game_compute_internal(game, key, open_work, job, open_job_free, g_free, NULL, NULL);
	}
	return LATTICE_CARD_NONE;
}

/* ── Shuffle and lock (this client's turn) ───────────────────────────── */

typedef struct
{
	guint             hand;
	guint             stage;
	gboolean          lock;
	gchar           **in;        /* NULL for the plaintext deck */
	MatrixGameSraKey *deck_key;  /* the lock's: from the shuffle */
} DeckJob;

typedef struct
{
	gchar           **out;
	MatrixGameSraKey *deck_key;            /* made by a shuffle */
	MatrixGameSraKey *pos_keys[N_CARDS];   /* made by a lock */
} DeckResult;

static void
deck_job_free(
	gpointer data
){
	DeckJob *job;

	job = data;
	g_strfreev(job->in);
	g_clear_object(&job->deck_key);
	g_free(job);
}

static void
deck_result_free(
	gpointer data
){
	DeckResult *r;
	guint i;

	r = data;
	g_strfreev(r->out);
	g_clear_object(&r->deck_key);
	for (i = 0; i < N_CARDS; i++)
		g_clear_object(&r->pos_keys[i]);
	g_free(r);
}

/*
 * deck_work:
 *
 * A shuffle: a fresh deck key, every card encrypted with it, the deck
 * permuted.  A lock: the deck key's layer removed from every position
 * and a fresh key per position added.  Encrypting validates every
 * element (length, range, subgroup) before the key touches it.
 */
static gpointer
deck_work(
	gpointer data,
	GError **error
){
	DeckJob *job;
	DeckResult *r;
	guint i;

	job = data;
	r = g_new0(DeckResult, 1);
	r->out = g_new0(gchar *, N_CARDS + 1);
	if (!job->lock)
	{
		g_autofree guint *perm = NULL;

		r->deck_key = matrix_game_sra_key_new(error);
		perm = matrix_game_random_permutation(N_CARDS, error);
		if (r->deck_key == NULL || perm == NULL)
			goto fail;
		for (i = 0; i < N_CARDS; i++)
		{
			g_autofree gchar *plain = NULL;
			const gchar *src;

			if (job->in == NULL)
			{
				plain = matrix_game_sra_encode_card(perm[i], error);
				src = plain;
			}
			else
				src = job->in[perm[i]];
			if (src == NULL)
				goto fail;
			r->out[i] = matrix_game_sra_key_encrypt(r->deck_key, src, error);
			if (r->out[i] == NULL)
				goto fail;
		}
		return r;
	}

	for (i = 0; i < N_CARDS; i++)
	{
		g_autofree gchar *bare = NULL;

		bare = matrix_game_sra_key_decrypt(job->deck_key, job->in[i], error);
		r->pos_keys[i] = matrix_game_sra_key_new(error);
		if (bare == NULL || r->pos_keys[i] == NULL)
			goto fail;
		r->out[i] = matrix_game_sra_key_encrypt(r->pos_keys[i], bare, error);
		if (r->out[i] == NULL)
			goto fail;
	}
	return r;

fail:
	deck_result_free(r);
	return NULL;
}

static JsonArray *
strv_to_array(
	gchar **strv
){
	JsonArray *array;
	guint i;

	array = json_array_new();
	for (i = 0; strv[i] != NULL; i++)
		json_array_add_string_element(array, strv[i]);
	return array;
}

/* The work is done: keep the keys, send the deck (or give up the hand). */
static void
deck_done(
	LatticeGame  *game,
	gpointer      result,
	const GError *error,
	gpointer      user_data
){
	DeckResult *r;
	HandSecrets *h;
	JsonObject *content;
	guint hand;
	guint i;
	gboolean lock;

	r = result;
	hand = GPOINTER_TO_UINT(user_data) >> 1;
	lock = GPOINTER_TO_UINT(user_data) & 1;
	h = hand_secrets(game, hand, TRUE);
	h->working = FALSE;
	content = json_object_new();
	json_object_set_int_member(content, "hand", hand);
	if (r == NULL)
	{
		/* an element from another player was malformed: this deal
		 * cannot go on */
		json_object_set_string_member(content, "reason", "bad deck");
		lattice_game_emit_action_internal(game, "void", content, "Could not use the deck; the hand is void.", NULL);
		return;
	}
	/* keys already kept for this step belong to a deck already sent:
	 * never replace them (that deck would no longer open) */
	if ((!lock && h->deck_key != NULL) || (lock && h->pos_keys[0] != NULL))
	{
		json_object_unref(content);
		return;
	}
	if (!lock)
		g_set_object(&h->deck_key, r->deck_key);
	else
		for (i = 0; i < N_CARDS; i++)
			g_set_object(&h->pos_keys[i], r->pos_keys[i]);
	json_object_set_array_member(content, "deck", strv_to_array(r->out));
	lattice_game_emit_action_internal(game, lock ? "lock" : "shuffle", content,
	                                  lock ? "Locked the deck." : "Shuffled the deck.", NULL);
}

/* ── Duties ──────────────────────────────────────────────────────────── */

gboolean
lattice_deck_is_elsewhere(
	LatticeGame       *game,
	const LatticeDeck *deck
){
	gint own = lattice_game_get_own_seat(game);
	gint me = own >= 0 ? lattice_deck_participant(deck, (guint)own) : -1;

	return me >= 0 && deck->stage > (guint)me && !lattice_game_is_session_internal(game, deck->session[me]);
}

gboolean
lattice_deck_keys_lost(
	LatticeGame *game,
	LatticeDeck *deck
){
	HandSecrets *h;
	gint own;
	gint me;

	own = lattice_game_get_own_seat(game);
	me = own >= 0 ? lattice_deck_participant(deck, (guint)own) : -1;
	if (me < 0 || deck->n == 0 || deck->void_)
		return FALSE;
	/* past our shuffle we need the deck key; past our lock, the
	 * position keys */
	if (deck->stage <= (guint)me)
		return FALSE;
	/* not lost: the user's other session has them */
	if (lattice_deck_is_elsewhere(game, deck))
		return FALSE;
	h = hand_secrets(game, deck->hand, FALSE);
	if (h == NULL || h->deck_key == NULL)
		return TRUE;
	return deck->stage > deck->n + (guint)me && h->pos_keys[0] == NULL;
}

void
lattice_deck_duties(
	LatticeGame *game,
	LatticeDeck *deck,
	gboolean     hand_over
){
	HandSecrets *h;
	gint own;
	gint me;
	guint pos;

	own = lattice_game_get_own_seat(game);
	me = own >= 0 ? lattice_deck_participant(deck, (guint)own) : -1;
	if (me < 0 || deck->void_ || deck->n == 0)
		return;
	/* one session shuffles, and the hand is that one's to the end */
	if (lattice_deck_is_elsewhere(game, deck))
		return;

	/* our shuffle or our lock */
	if (!lattice_deck_ready(deck) && deck->seats[deck->stage % deck->n] == (guint)own)
	{
		DeckJob *job;
		gboolean lock;

		lock = deck->stage >= deck->n;
		if (!lock && !lattice_game_plays_here_internal(game))
			return;
		h = hand_secrets(game, deck->hand, !lock);
		if (lock && (h == NULL || h->deck_key == NULL))
			return;   /* keys lost: lattice_deck_keys_lost() says so */
		/* once per step: running, or done and on its way */
		if (h->working || (!lock && h->deck_key != NULL) || (lock && h->pos_keys[0] != NULL))
			return;
		h->working = TRUE;
		job = g_new0(DeckJob, 1);
		job->hand = deck->hand;
		job->stage = deck->stage;
		job->lock = lock;
		job->in = deck->stage > 0 ? g_strdupv(deck->decks[deck->stage - 1]) : NULL;
		job->deck_key = lock ? g_object_ref(h->deck_key) : NULL;
		lattice_game_compute_internal(game, NULL, deck_work, job, deck_job_free, deck_result_free,
		                              deck_done, GUINT_TO_POINTER((deck->hand << 1) | (lock ? 1u : 0u)));
		return;
	}
	if (!lattice_deck_ready(deck))
		return;
	h = hand_secrets(game, deck->hand, FALSE);
	if (h == NULL || h->pos_keys[0] == NULL)
		return;

	/* the keys the game asked for */
	{
		JsonObject *keys;
		g_autofree gchar *claim = NULL;
		guint n;

		claim = g_strdup_printf("keys:%u", deck->hand);
		keys = json_object_new();
		n = 0;
		for (pos = 0; pos < N_CARDS; pos++)
		{
			gchar *secret;
			g_autofree gchar *name = NULL;

			if (!needs_key(deck, pos, (guint)me))
				continue;
			secret = matrix_game_sra_key_export_secret(h->pos_keys[pos]);
			name = g_strdup_printf("%u", pos);
			json_object_set_string_member(keys, name, secret);
			matrix_secure_free_string(secret);
			n++;
		}
		if (n > 0 && lattice_game_claim_duty_internal(game, claim))
		{
			JsonObject *content;

			content = json_object_new();
			json_object_set_int_member(content, "hand", deck->hand);
			json_object_set_object_member(content, "keys", keys);
			lattice_game_emit_action_internal(game, "keys", content, "Dealt cards.", NULL);
			return;
		}
		json_object_unref(keys);
	}

	/* after the hand, every key, so everyone can check the deal */
	if (hand_over && !deck->audited[me] && h->deck_key != NULL)
	{
		g_autofree gchar *claim = NULL;
		JsonObject *content;
		JsonArray *all;
		gchar *secret;

		claim = g_strdup_printf("audit:%u", deck->hand);
		if (!lattice_game_claim_duty_internal(game, claim))
			return;
		all = json_array_new();
		for (pos = 0; pos < N_CARDS; pos++)
		{
			secret = matrix_game_sra_key_export_secret(h->pos_keys[pos]);
			json_array_add_string_element(all, secret);
			matrix_secure_free_string(secret);
		}
		content = json_object_new();
		json_object_set_int_member(content, "hand", deck->hand);
		secret = matrix_game_sra_key_export_secret(h->deck_key);
		json_object_set_string_member(content, "deck_key", secret);
		matrix_secure_free_string(secret);
		json_object_set_array_member(content, "keys", all);
		lattice_game_emit_action_internal(game, "audit", content, "Showed the keys of the hand.", NULL);
	}
}

/* ── Audit ───────────────────────────────────────────────────────────── */

typedef struct
{
	gchar  **in_shuffle;   /* the deck the participant shuffled (NULL: plaintext) */
	gchar  **out_shuffle;
	gchar  **in_lock;
	gchar  **out_lock;
	gchar   *deck_key;
	gchar  **pos_keys;     /* the audited keys, 52 */
	gchar  **released;     /* the keys released during the hand (52, NULL holes) */
} AuditJob;

static void
audit_job_free(
	gpointer data
){
	AuditJob *job;
	guint i;

	job = data;
	g_strfreev(job->in_shuffle);
	g_strfreev(job->out_shuffle);
	g_strfreev(job->in_lock);
	g_strfreev(job->out_lock);
	g_free(job->deck_key);
	g_strfreev(job->pos_keys);
	for (i = 0; i < N_CARDS; i++)
		g_free(job->released[i]);
	g_free(job->released);
	g_free(job);
}

/*
 * audit_work:
 *
 * Re-checks one participant: the shuffle output is the input encrypted
 * with the deck key, in some order (compared as sorted lists); every
 * lock output is the position key over the input without the deck key;
 * every key released during the hand is the audited one.  The result
 * is 1 (honest) or -1 (caught).
 */
static gpointer
audit_work(
	gpointer data,
	GError **error
){
	AuditJob *job;
	g_autoptr(MatrixGameSraKey) deck_key = NULL;
	g_autoptr(GPtrArray) expect = NULL;
	g_autoptr(GPtrArray) got = NULL;
	gint *verdict;
	guint i;

	job = data;
	verdict = g_new(gint, 1);
	*verdict = -1;
	deck_key = matrix_game_sra_key_new_from_secret(job->deck_key, NULL);
	if (deck_key == NULL)
		return verdict;

	expect = g_ptr_array_new_with_free_func(g_free);
	got = g_ptr_array_new();
	for (i = 0; i < N_CARDS; i++)
	{
		g_autofree gchar *plain = NULL;
		const gchar *src;
		gchar *enc;

		if (job->in_shuffle == NULL)
		{
			plain = matrix_game_sra_encode_card(i, NULL);
			src = plain;
		}
		else
			src = job->in_shuffle[i];
		enc = src != NULL ? matrix_game_sra_key_encrypt(deck_key, src, NULL) : NULL;
		if (enc == NULL)
			return verdict;
		g_ptr_array_add(expect, enc);
		g_ptr_array_add(got, job->out_shuffle[i]);
	}
	g_ptr_array_sort_values(expect, (GCompareFunc)g_strcmp0);
	g_ptr_array_sort_values(got, (GCompareFunc)g_strcmp0);
	for (i = 0; i < N_CARDS; i++)
		if (g_strcmp0(g_ptr_array_index(expect, i), g_ptr_array_index(got, i)) != 0)
			return verdict;

	for (i = 0; i < N_CARDS; i++)
	{
		g_autoptr(MatrixGameSraKey) pos_key = NULL;
		g_autofree gchar *bare = NULL;
		g_autofree gchar *enc = NULL;

		if (job->released[i] != NULL && g_strcmp0(job->released[i], job->pos_keys[i]) != 0)
			return verdict;
		pos_key = matrix_game_sra_key_new_from_secret(job->pos_keys[i], NULL);
		if (pos_key == NULL)
			return verdict;
		bare = matrix_game_sra_key_decrypt(deck_key, job->in_lock[i], NULL);
		enc = bare != NULL ? matrix_game_sra_key_encrypt(pos_key, bare, NULL) : NULL;
		if (enc == NULL || g_strcmp0(enc, job->out_lock[i]) != 0)
			return verdict;
	}
	*verdict = 1;
	return verdict;
}

gint
lattice_deck_audit_verdict(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        participant
){
	g_autofree gchar *key = NULL;
	gpointer result;
	gboolean failed;
	GChecksum *sum;
	guint i;

	if (participant >= deck->n || !deck->audited[participant] || !lattice_deck_ready(deck))
		return 0;

	/* keyed on everything the check reads */
	sum = g_checksum_new(G_CHECKSUM_SHA256);
	for (i = 0; i < 2 * deck->n; i++)
		g_checksum_update(sum, (const guchar *)deck->decks[i][0], -1);
	g_checksum_update(sum, (const guchar *)deck->audit_deck_key[participant], -1);
	for (i = 0; i < N_CARDS; i++)
		g_checksum_update(sum, (const guchar *)deck->audit_keys[participant][i], -1);
	key = g_strdup_printf("audit:%u:%u:%s", deck->hand, participant, g_checksum_get_string(sum));
	g_checksum_free(sum);

	if (lattice_game_cache_lookup_internal(game, key, &result, &failed))
		return failed ? -1 : *(gint *)result;

	{
		AuditJob *job;

		job = g_new0(AuditJob, 1);
		job->in_shuffle = participant > 0 ? g_strdupv(deck->decks[participant - 1]) : NULL;
		job->out_shuffle = g_strdupv(deck->decks[participant]);
		job->in_lock = g_strdupv(deck->decks[deck->n + participant - 1]);
		job->out_lock = g_strdupv(deck->decks[deck->n + participant]);
		job->deck_key = g_strdup(deck->audit_deck_key[participant]);
		job->pos_keys = g_strdupv(deck->audit_keys[participant]);
		job->released = g_new0(gchar *, N_CARDS);
		for (i = 0; i < N_CARDS; i++)
			job->released[i] = g_strdup(deck->keys[i][participant]);
		lattice_game_compute_internal(game, key, audit_work, job, audit_job_free, g_free, NULL, NULL);
	}
	return 0;
}
