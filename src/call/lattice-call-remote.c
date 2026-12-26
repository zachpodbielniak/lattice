/* lattice-call-remote.c - a call the lattice daemon is in, in a client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The call itself (its keys, its membership, the microphone, the camera
 * and the speakers) is the daemon's, which runs on this machine as this
 * user.  A client has a LatticeCall that shows its state and asks for
 * what the user does; the questions before a join (another call server,
 * no encryption) are asked in the client and checked again in the daemon.
 *
 * Video crosses in a file of the runtime directory only this user can
 * open: the daemon writes a picture into it, says so (call.frame) and
 * writes the next one when the client has answered.  A slow client so
 * misses pictures and never sees half of one.
 */

#include "lattice.h"
#include "call/lattice-call-private.h"
#include "ipc/lattice-remote-private.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── both ways ───────────────────────────────────────────────────────── */

JsonObject *
lattice_call_to_json_internal(
	LatticeCall *self
){
	JsonObject *object = json_object_new();
	JsonArray *list = json_array_new();
	guint i;

	lattice_ipc_set_enum(object, "state", LATTICE_TYPE_CALL_STATE, (gint)self->state);
	lattice_ipc_set_enum(object, "intent", LATTICE_TYPE_CALL_INTENT, (gint)self->intent);
	lattice_ipc_set_string(object, "error", self->error_message);
	json_object_set_boolean_member(object, "ongoing", self->ongoing);
	json_object_set_boolean_member(object, "ringing", self->ringing);
	lattice_ipc_set_string(object, "caller_id", self->caller_id);
	lattice_ipc_set_string(object, "caller_name", self->caller_name);
	lattice_ipc_set_enum(object, "ring_intent", LATTICE_TYPE_CALL_INTENT, (gint)self->ring_intent);
	json_object_set_boolean_member(object, "room_encrypted", self->room_encrypted);
	json_object_set_boolean_member(object, "encrypted", self->encrypted);
	json_object_set_boolean_member(object, "direct", self->is_direct);
	json_object_set_boolean_member(object, "can_encrypt", self->rtc != NULL && lattice_call_rtc_e2ee_available(self->rtc));
	json_object_set_boolean_member(object, "proxied", self->rtc != NULL && lattice_call_rtc_is_proxied(self->rtc));
	json_object_set_boolean_member(object, "muted", self->mic_muted);
	json_object_set_boolean_member(object, "camera", self->camera_enabled);
	json_object_set_boolean_member(object, "screen", self->screen_sharing);
	json_object_set_boolean_member(object, "media", self->media_enabled);
	json_object_set_boolean_member(object, "recording", lattice_call_get_recording(self));
	lattice_ipc_set_string(object, "unavailable", lattice_call_get_unavailable_reason(self));
	lattice_ipc_set_string(object, "server", self->foreign_service);
	lattice_ipc_set_string(object, "server_host", self->foreign_host);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->participants)); i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "key", lattice_call_participant_get_key_internal(p));
		lattice_ipc_set_string(o, "user_id", lattice_call_participant_get_user_id(p));
		lattice_ipc_set_string(o, "device_id", lattice_call_participant_get_device_id(p));
		lattice_ipc_set_string(o, "name", lattice_call_participant_get_display_name(p));
		lattice_ipc_set_string(o, "avatar_mxc", lattice_call_participant_get_avatar_mxc(p));
		json_object_set_boolean_member(o, "local", lattice_call_participant_get_is_local(p));
		json_object_set_boolean_member(o, "audio", lattice_call_participant_get_has_audio(p));
		json_object_set_boolean_member(o, "video", lattice_call_participant_get_has_video(p));
		json_object_set_boolean_member(o, "audio_muted", lattice_call_participant_get_audio_muted(p));
		json_object_set_boolean_member(o, "video_muted", lattice_call_participant_get_video_muted(p));
		json_object_set_boolean_member(o, "speaking", lattice_call_participant_get_speaking(p));
		json_object_set_boolean_member(o, "encrypted", lattice_call_participant_get_encrypted(p));
		json_object_set_boolean_member(o, "screen", lattice_call_participant_get_has_screen_share(p));
		lattice_ipc_set_enum(o, "trust", LATTICE_TYPE_TRUST_LEVEL, (gint)lattice_call_participant_get_trust(p));
		json_array_add_object_element(list, o);
	}
	json_object_set_array_member(object, "participants", list);
	return object;
}

/* ── the client's side ───────────────────────────────────────────────── */

LatticeCall *
lattice_call_new_remote_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	LatticeConfig  *config,
	gboolean        room_encrypted,
	gboolean        is_direct
){
	LatticeCall *self = lattice_call_new_internal(room_id, config, room_encrypted, is_direct);

	self->remote = TRUE;
	self->remote_unavailable = g_strdup("Calls are not ready yet");
	g_set_weak_pointer(&self->account, account);
	return self;
}

static LatticeCallParticipant *
find_participant(
	LatticeCall *self,
	const gchar *key,
	guint       *position
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->participants)); i++)
	{
		LatticeCallParticipant *p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		if (g_strcmp0(lattice_call_participant_get_key_internal(p), key) == 0)
		{
			if (position != NULL)
				*position = i;
			return p;
		}
		g_object_unref(p);
	}
	return NULL;
}

/* The tiles: who is known keeps the object the frontend draws. */
static void
take_participants(
	LatticeCall *self,
	JsonArray   *list
){
	g_autoptr(GPtrArray) now = g_ptr_array_new_with_free_func(g_object_unref);
	gboolean same;
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *key = o != NULL ? lattice_ipc_get_string(o, "key") : NULL;
		LatticeCallParticipant *p;

		if (key == NULL)
			continue;
		p = find_participant(self, key, NULL);
		if (p == NULL)
			p = lattice_call_participant_new_internal(key, lattice_ipc_get_string(o, "user_id"),
			                                          lattice_ipc_get_string(o, "device_id"),
			                                          lattice_ipc_get_bool(o, "local"));
		lattice_call_participant_set_profile_internal(p, lattice_ipc_get_string(o, "name"),
		                                              lattice_ipc_get_string(o, "avatar_mxc"));
		lattice_call_participant_set_media_internal(p, lattice_ipc_get_bool(o, "audio"), lattice_ipc_get_bool(o, "video"),
		                                            lattice_ipc_get_bool(o, "audio_muted"),
		                                            lattice_ipc_get_bool(o, "video_muted"),
		                                            lattice_ipc_get_bool(o, "encrypted"));
		lattice_call_participant_set_screen_share_internal(p, lattice_ipc_get_bool(o, "screen"));
		lattice_call_participant_set_speaking_internal(p, lattice_ipc_get_bool(o, "speaking"));
		lattice_call_participant_set_trust_internal(p, (LatticeTrustLevel)lattice_ipc_get_enum(o, "trust",
		                                                                                       LATTICE_TYPE_TRUST_LEVEL,
		                                                                                       LATTICE_TRUST_LEVEL_NONE));
		g_ptr_array_add(now, p);
	}
	same = now->len == g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; same && i < now->len; i++)
	{
		g_autoptr(GObject) had = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		same = (gpointer)had == now->pdata[i];
	}
	if (!same)
		g_list_store_splice(self->participants, 0, g_list_model_get_n_items(G_LIST_MODEL(self->participants)), now->pdata,
		                    now->len);
}

void
lattice_call_apply_json_internal(
	LatticeCall *self,
	JsonObject  *object
){
	gboolean ringing;
	gboolean recording;

	if (object == NULL)
		return;
	g_object_freeze_notify(G_OBJECT(self));
	g_free(self->remote_unavailable);
	self->remote_unavailable = g_strdup(lattice_ipc_get_string(object, "unavailable"));
	self->remote_e2ee = lattice_ipc_get_bool(object, "can_encrypt");
	self->remote_proxied = lattice_ipc_get_bool(object, "proxied");
	self->is_direct = lattice_ipc_get_bool(object, "direct");
	self->media_enabled = lattice_ipc_get_bool(object, "media");
	g_free(self->foreign_service);
	self->foreign_service = g_strdup(lattice_ipc_get_string(object, "server"));
	g_free(self->foreign_host);
	self->foreign_host = g_strdup(lattice_ipc_get_string(object, "server_host"));
	self->intent = (LatticeCallIntent)lattice_ipc_get_enum(object, "intent", LATTICE_TYPE_CALL_INTENT,
	                                                       LATTICE_CALL_INTENT_AUDIO);
	g_object_notify(G_OBJECT(self), "intent");
	take_participants(self, lattice_ipc_get_array(object, "participants"));
	lattice_call_set_encrypted_internal(self, lattice_ipc_get_bool(object, "room_encrypted"),
	                                    lattice_ipc_get_bool(object, "encrypted"));
	lattice_call_set_mic_internal(self, lattice_ipc_get_bool(object, "muted"));
	lattice_call_set_camera_internal(self, lattice_ipc_get_bool(object, "camera"));
	lattice_call_set_state_internal(self, (LatticeCallState)lattice_ipc_get_enum(object, "state", LATTICE_TYPE_CALL_STATE,
	                                                                             LATTICE_CALL_STATE_IDLE),
	                                lattice_ipc_get_string(object, "error"));
	lattice_call_set_screen_sharing_internal(self, lattice_ipc_get_bool(object, "screen"));
	/* the ring's time is the daemon's to keep */
	g_free(self->caller_id);
	self->caller_id = g_strdup(lattice_ipc_get_string(object, "caller_id"));
	g_free(self->caller_name);
	self->caller_name = g_strdup(lattice_ipc_get_string(object, "caller_name"));
	self->ring_intent = (LatticeCallIntent)lattice_ipc_get_enum(object, "ring_intent", LATTICE_TYPE_CALL_INTENT,
	                                                            LATTICE_CALL_INTENT_AUDIO);
	ringing = lattice_ipc_get_bool(object, "ringing");
	if (ringing != self->ringing)
	{
		self->ringing = ringing;
		g_object_notify(G_OBJECT(self), "caller-name");
		g_object_notify(G_OBJECT(self), "ringing");
	}
	lattice_call_set_ongoing_internal(self, lattice_ipc_get_bool(object, "ongoing"));
	recording = lattice_ipc_get_bool(object, "recording");
	if (recording != self->remote_recording)
	{
		self->remote_recording = recording;
		g_object_notify(G_OBJECT(self), "recording");
	}
	g_object_thaw_notify(G_OBJECT(self));
}

/* The daemon went: whatever call there was is over. */
void
lattice_call_remote_lost_internal(
	LatticeCall *self
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->participants)); i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		lattice_call_participant_clear_frame_internal(p);
		lattice_call_participant_clear_screen_frame_internal(p);
	}
	if (lattice_call_get_joined(self))
		lattice_call_set_state_internal(self, LATTICE_CALL_STATE_FAILED, "The lattice daemon is not running");
	if (self->ringing)
	{
		self->ringing = FALSE;
		g_object_notify(G_OBJECT(self), "ringing");
	}
}

/* The picture in @path, copied; NULL unless it is what was announced. */
static GBytes *
read_frame(
	const gchar *path,
	gsize        length
){
	g_autofree gchar *dir = g_build_filename(g_get_user_runtime_dir(), "lattice", G_DIR_SEPARATOR_S, NULL);
	struct stat st;
	gpointer map;
	GBytes *bytes;
	gint fd;

	if (path == NULL || !g_str_has_prefix(path, dir) || strchr(path + strlen(dir), G_DIR_SEPARATOR) != NULL)
		return NULL;
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (guint64)st.st_size < length)
	{
		close(fd);
		return NULL;
	}
	map = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return NULL;
	bytes = g_bytes_new(map, length);
	munmap(map, length);
	return bytes;
}

void
lattice_call_remote_frame_internal(
	LatticeCall *self,
	JsonObject  *params
){
	g_autoptr(LatticeCallParticipant) p = find_participant(self, lattice_ipc_get_string(params, "key"), NULL);
	gboolean screen = lattice_ipc_get_bool(params, "screen");
	gint64 width = lattice_ipc_get_int(params, "width", 0);
	gint64 height = lattice_ipc_get_int(params, "height", 0);
	gint64 stride = lattice_ipc_get_int(params, "stride", 0);
	g_autoptr(GBytes) bytes = NULL;

	if (p == NULL)
		return;
	if (width > 0 && width <= 16384 && height > 0 && height <= 16384 && stride >= width * 4 && stride <= 16384 * 4 + 256)
		bytes = read_frame(lattice_ipc_get_string(params, "path"), (gsize)(stride * height));
	if (bytes == NULL && screen)
		lattice_call_participant_clear_screen_frame_internal(p);
	else if (bytes == NULL)
		lattice_call_participant_clear_frame_internal(p);
	else if (screen)
		lattice_call_participant_push_screen_frame_internal(p, bytes, (guint)width, (guint)height, (guint)stride);
	else
		lattice_call_participant_push_frame_internal(p, bytes, (guint)width, (guint)height, (guint)stride);
}

/* ── what the user does ──────────────────────────────────────────────── */

void
lattice_call_remote_tell_internal(
	LatticeCall *self,
	const gchar *method,
	const gchar *name,
	gboolean     value
){
	LatticeRemoteAccount *remote = self->account != NULL ? lattice_account_get_remote_internal(self->account) : NULL;
	JsonObject *params;

	if (remote == NULL)
		return;
	params = json_object_new();
	lattice_ipc_set_string(params, "room", self->room_id);
	if (name != NULL)
		json_object_set_boolean_member(params, name, value);
	lattice_remote_account_tell(remote, method, params);
}

static gpointer
read_devices(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	LatticeCall *self = g_task_get_source_object(task);
	JsonArray *list = lattice_ipc_get_array(reply, "devices");
	guint i;

	(void)error;
	g_list_store_remove_all(self->microphones);
	g_list_store_remove_all(self->cameras);
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autoptr(LatticeCallDevice) device = NULL;
		LatticeCallDeviceKind kind;

		if (o == NULL)
			continue;
		kind = (LatticeCallDeviceKind)lattice_ipc_get_enum(o, "kind", LATTICE_TYPE_CALL_DEVICE_KIND,
		                                                   LATTICE_CALL_DEVICE_KIND_MICROPHONE);
		device = lattice_call_device_new(lattice_ipc_get_string(o, "name"), kind);
		lattice_call_device_set_selected_internal(device, lattice_ipc_get_bool(o, "selected"));
		g_list_store_append(kind == LATTICE_CALL_DEVICE_KIND_CAMERA ? self->cameras : self->microphones, device);
	}
	return NULL;
}

static void
on_devices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_debug("call devices from the daemon: %s", error->message);
}

void
lattice_call_remote_list_devices_internal(
	LatticeCall *self
){
	lattice_remote_ask_internal(self->account, self, lattice_call_remote_list_devices_internal, read_devices, NULL, NULL,
	                            on_devices, NULL, "call.devices", "room", 's', self->room_id, NULL);
}
