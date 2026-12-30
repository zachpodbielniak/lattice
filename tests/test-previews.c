/* test-previews.c - the text of a push notification, read on the device
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <matrix-glib.h>

#include <string.h>

#define ROOM "!r:x"

/* made by data/push/lattice_push.py for this key: both must agree */
static const gchar gateway_key[] = "AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA=";
static const gchar gateway_public[] = "B6N8vBQgk8i3VdwbEOhstCY3StFqqFPtC9/AsrhtHHw";
static const gchar gateway_message[] =
	"{\"aps\":{\"alert\":{\"body\":\"New message\"},\"mutable-content\":1},\"org.lattice.sealed\":{\""
	"ciphertext\":\"zJIKK/EDqE1LJzx4ylUhSQsopHFptS55Krr5M5xsH+QT0AgZrcGbqIXFGT968LZfruA+270u0cqT7OMqn"
	"Lx/ruAKFH3BPRUXx0hiLyClBAi2kplzyWaOY2Ova8jVy4bKhO8z6WBtwItwCxgbc6MFUXTi6gS8VTudSbwmywZuSnPJIRKe6"
	"mPIo/XrCRARN4BMBl/c/DyRWSytrQJ6monCZuH/h1SNQppkyTEiSM2Ixu4\",\"mac\":\"qzgUzOUna+8\",\"ephemeral"
	"\":\"ioN9t9AtIvaQ6iZtT+cEIE+iZ3Uu0jUNhN88az8AdBM\"},\"room_id\":\"!r:x\",\"event_id\":\"$1\",\"u"
	"nread_count\":2}";

static JsonObject *
parsed(
	const gchar *text
){
	g_autoptr(JsonNode) node = NULL;

	g_assert_nonnull(text);
	node = json_from_string(text, NULL);
	g_assert_nonnull(node);
	return json_node_dup_object(node);
}

static gchar *
keys_file(
	const gchar *key,
	const gchar *name,
	const gchar *session
){
	return name != NULL ? g_strdup_printf("{\"key\":\"%s\",\"sessions\":{\"%s\":\"%s\"}}", key, name, session)
	                    : g_strdup_printf("{\"key\":\"%s\",\"sessions\":{}}", key);
}

/* A notification as the gateway makes it of @event. */
static gchar *
sealed(
	const gchar *public_key,
	const gchar *event
){
	g_autoptr(GBytes) plain = g_bytes_new(event, strlen(event));
	g_autoptr(GError) error = NULL;
	g_autofree gchar *ciphertext = NULL;
	g_autofree gchar *mac = NULL;
	g_autofree gchar *ephemeral = NULL;

	g_assert_true(matrix_crypto_provider_pk_encrypt(matrix_crypto_provider_get_default(), public_key, plain,
	                                                &ciphertext, &mac, &ephemeral, &error));
	g_assert_no_error(error);
	return g_strdup_printf("{\"room_id\":\"" ROOM "\",\"org.lattice.sealed\":"
	                       "{\"ciphertext\":\"%s\",\"mac\":\"%s\",\"ephemeral\":\"%s\"}}", ciphertext, mac, ephemeral);
}

static void
test_gateway(void)
{
	g_autofree gchar *public_key = lattice_preview_key_get_public(gateway_key, NULL);
	g_autofree gchar *keys = keys_file(gateway_key, NULL, NULL);
	g_autofree gchar *text = lattice_preview_open(gateway_message, keys);
	g_autoptr(JsonObject) answer = parsed(text);
	g_autofree gchar *held = lattice_previews_get_key(keys);

	g_assert_cmpstr(held, ==, gateway_key);
	g_assert_null(lattice_previews_get_key(NULL));
	g_assert_null(lattice_previews_get_key("{\"key\":\"AAAA\"}"));
	g_assert_cmpstr(public_key, ==, gateway_public);
	g_assert_cmpstr(json_object_get_string_member(answer, "title"), ==, "Zo\303\253 \360\237\246\212");
	g_assert_cmpstr(json_object_get_string_member(answer, "subtitle"), ==, "Team");
	g_assert_cmpstr(json_object_get_string_member(answer, "body"), ==, "hello there");
	g_assert_cmpstr(json_object_get_string_member(answer, "thread"), ==, ROOM);
}

static void
test_text(void)
{
	static const struct {
		const gchar *rest;      /* after the sender */
		const gchar *body;      /* NULL: none */
		const gchar *subtitle;
	} cases[] = {
		{ "\"room_name\":\"Zoe\",\"type\":\"m.room.message\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"a\\nb\"}", "a b", NULL },
		{ "\"room_name\":\"R\",\"type\":\"m.room.message\",\"content\":{\"msgtype\":\"m.image\",\"body\":\"x.png\"}", "Sent an image", "R" },
		{ "\"type\":\"m.room.message\",\"content\":{\"msgtype\":\"m.audio\",\"org.matrix.msc3245.voice\":{}}", "Sent a voice message", NULL },
		{ "\"type\":\"m.room.message\",\"content\":{\"msgtype\":\"m.text\",\"body\":\"* n\",\"m.new_content\":{\"msgtype\":\"m.text\",\"body\":\"n\"}}", "n", NULL },
		{ "\"type\":\"m.room.message\",\"content\":{\"msgtype\":3,\"body\":[]}", NULL, NULL },
		{ "\"type\":\"m.room.message\",\"content\":7", NULL, NULL },
		{ "\"type\":\"m.room.encrypted\",\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\",\"session_id\":\"s\",\"ciphertext\":\"AAAA\"}", NULL, NULL },
		{ "\"type\":\"m.room.encrypted\"", NULL, NULL }
	};
	g_autofree gchar *public_key = NULL;
	g_autofree gchar *key = lattice_preview_key_new(&public_key, NULL);
	g_autofree gchar *keys = keys_file(key, ROOM "|s", "junk");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *event = g_strdup_printf("{\"sender\":\"@z:x\",\"sender_display_name\":\"Zoe\",%s}", cases[i].rest);
		g_autofree gchar *message = sealed(public_key, event);
		g_autofree gchar *text = lattice_preview_open(message, keys);
		g_autoptr(JsonObject) answer = parsed(text);

		g_assert_cmpstr(json_object_get_string_member(answer, "title"), ==, "Zoe");
		g_assert_cmpstr(json_object_get_string_member_with_default(answer, "body", NULL), ==, cases[i].body);
		g_assert_cmpstr(json_object_get_string_member_with_default(answer, "subtitle", NULL), ==, cases[i].subtitle);
	}
}

/* Nothing for this device: the notification stays "New message". */
static void
test_refused(void)
{
	g_autofree gchar *public_key = NULL;
	g_autofree gchar *key = lattice_preview_key_new(&public_key, NULL);
	g_autofree gchar *keys = keys_file(key, NULL, NULL);
	static const gchar *const messages[] = {
		"", "7", "[]", "{}", "{\"room_id\":\"" ROOM "\"}", "{\"room_id\":\"" ROOM "\",\"org.lattice.sealed\":1}",
		"{\"room_id\":\"" ROOM "\",\"org.lattice.sealed\":{\"ciphertext\":\"AA\",\"mac\":\"AA\",\"ephemeral\":\"AA\"}}"
	};
	guint i;

	/* of another key */
	g_assert_null(lattice_preview_open(gateway_message, keys));
	g_assert_null(lattice_preview_open(gateway_message, ""));
	g_assert_null(lattice_preview_open(gateway_message, "{\"key\":\"AAAA\"}"));
	for (i = 0; i < G_N_ELEMENTS(messages); i++)
		g_assert_null(lattice_preview_open(messages[i], keys));
	g_assert_null(lattice_preview_key_get_public("AAAA", NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/previews/gateway", test_gateway);
	g_test_add_func("/previews/text", test_text);
	g_test_add_func("/previews/refused", test_refused);
	return g_test_run();
}
