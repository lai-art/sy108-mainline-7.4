/* SPDX-License-Identifier: GPL-2.0-only
 * Incoming SMS forwarding.
 *
 * A complete (concatenated) message is relayed exactly once to a phone
 * number, an HTTP endpoint, or both. The scan runs on the controller worker
 * thread right after archive/publish, so it owns the AT channel and can reuse
 * the normal SMS submission path. Delivery state is stored on the inbox rows,
 * which makes a relay idempotent across restarts and a failed webhook
 * retryable a bounded number of times.
 */
#include "cellular.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FORWARD_MAX_ATTEMPTS 3
#define FORWARD_TEXT_LIMIT 800
#define FORWARD_FIELD 512

struct forward_config {
	bool enabled, include_sender;
	char number[32], webhook[FORWARD_FIELD], token[256];
	char peers[FORWARD_FIELD], keywords[FORWARD_FIELD];
};

static void copy_field(char *out, size_t size, const char *value)
{
	snprintf(out, size, "%s", value ? value : "");
}

static int config_load(struct forward_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	J *sections = cell_config_sections();
	if (!sections)
		return -1;
	J *row = get(sections, "forward");
	/* No section means the feature was never provisioned; stay silent. */
	if (!row) {
		json_object_put(sections);
		return 0;
	}
	cfg->enabled = text_equal(str(row, "enabled"), "1");
	cfg->include_sender = !text_equal(str(row, "include_sender"), "0");
	copy_field(cfg->number, sizeof(cfg->number), str(row, "number"));
	copy_field(cfg->webhook, sizeof(cfg->webhook), str(row, "webhook"));
	copy_field(cfg->token, sizeof(cfg->token), str(row, "token"));
	copy_field(cfg->peers, sizeof(cfg->peers), str(row, "peers"));
	copy_field(cfg->keywords, sizeof(cfg->keywords), str(row, "keywords"));
	json_object_put(sections);
	return 0;
}

J *sms_forward_config(void)
{
	struct forward_config cfg;
	if (config_load(&cfg) < 0)
		return NULL;
	J *out = json_object_new_object();
	boolean(out, "enabled", cfg.enabled);
	boolean(out, "include_sender", cfg.include_sender);
	/* The token itself is a credential; only expose whether one is set. */
	boolean(out, "token_set", cfg.token[0] != 0);
	string(out, "number", cfg.number);
	string(out, "webhook", cfg.webhook);
	string(out, "peers", cfg.peers);
	string(out, "keywords", cfg.keywords);
	return out;
}

int sms_forward_validate(J *args)
{
	const char *const names[] = {"enabled",  "number", "webhook", "token",
				     "peers",    "keywords", "include_sender"};
	if (!keys(args, names, 7))
		return errorf(CELL_INVALID, "Invalid SMS forwarding settings");
	if (!json_object_is_type(get(args, "enabled"), json_type_boolean) ||
	    !json_object_is_type(get(args, "include_sender"), json_type_boolean))
		return errorf(CELL_INVALID, "Invalid SMS forwarding switches");
	const char *const texts[] = {"number", "webhook", "token", "peers", "keywords"};
	for (size_t i = 0; i < 5; i++)
		if (!json_object_is_type(get(args, texts[i]), json_type_string))
			return errorf(CELL_INVALID, "Invalid SMS forwarding text");
	const char *number = str(args, "number"), *webhook = str(args, "webhook"),
		   *token = str(args, "token");
	if (*number && sms_validate_number(number) < 0)
		return -1;
	if (*webhook && strncmp(webhook, "http://", 7) && strncmp(webhook, "https://", 8))
		return errorf(CELL_INVALID, "SMS forwarding URL must use http or https");
	if (strlen(token) > 200)
		return errorf(CELL_INVALID, "SMS forwarding token is too long");
	return 0;
}

J *sms_forward_save(J *args)
{
	if (sms_forward_validate(args) < 0)
		return NULL;
	J *values = json_object_new_object();
	string(values, "forward", "forward");
	string(values, "forward.enabled",
	       json_object_get_boolean(get(args, "enabled")) ? "1" : "0");
	string(values, "forward.include_sender",
	       json_object_get_boolean(get(args, "include_sender")) ? "1" : "0");
	string(values, "forward.number", str(args, "number"));
	string(values, "forward.webhook", str(args, "webhook"));
	string(values, "forward.token", str(args, "token"));
	string(values, "forward.peers", str(args, "peers"));
	string(values, "forward.keywords", str(args, "keywords"));
	int rc = cell_config_commit(values, NULL);
	json_object_put(values);
	return rc < 0 ? NULL : sms_forward_config();
}

static char *trim(char *s)
{
	while (*s == ' ' || *s == '\t')
		s++;
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t'))
		*--end = 0;
	return s;
}

static bool peer_match(const char *list, const char *peer)
{
	if (!list || !*list || !peer)
		return true;
	char copy[FORWARD_FIELD];
	snprintf(copy, sizeof(copy), "%s", list);
	const char *number = peer[0] == '+' ? peer + 1 : peer;
	for (char *save = NULL, *item = strtok_r(copy, ",", &save); item;
	     item = strtok_r(NULL, ",", &save)) {
		char *token = trim(item);
		if (!*token)
			continue;
		if (!strcmp(token, "*"))
			return true;
		const char *wanted = token[0] == '+' ? token + 1 : token;
		if (!strcmp(wanted, number) || !strncmp(number, wanted, strlen(wanted)))
			return true;
	}
	return false;
}

static bool keyword_match(const char *list, const char *text)
{
	if (!list || !*list)
		return true;
	if (!text)
		return false;
	char copy[FORWARD_FIELD];
	snprintf(copy, sizeof(copy), "%s", list);
	for (char *save = NULL, *item = strtok_r(copy, ",", &save); item;
	     item = strtok_r(NULL, ",", &save)) {
		char *token = trim(item);
		if (*token && strstr(text, token))
			return true;
	}
	return false;
}

/* Trim at a UTF-8 boundary so a long message cannot produce a split scalar. */
static void limit_utf8(char *s, size_t limit)
{
	size_t length = strlen(s);
	if (length <= limit)
		return;
	size_t cut = limit;
	while (cut && ((unsigned char)s[cut] & 0xc0) == 0x80)
		cut--;
	s[cut] = 0;
}

static char *forward_text(const struct forward_config *cfg, const char *sender,
			  const char *text)
{
	if (!cfg->include_sender || !sender || !*sender) {
		char *copy = strdup(text ? text : "");
		if (copy)
			limit_utf8(copy, FORWARD_TEXT_LIMIT);
		return copy;
	}
	char prefix[48];
	snprintf(prefix, sizeof(prefix), "[%s] ", sender);
	size_t size = strlen(prefix) + (text ? strlen(text) : 0) + 1;
	char *out = malloc(size);
	if (!out)
		return NULL;
	snprintf(out, size, "%s%s", prefix, text ? text : "");
	limit_utf8(out, FORWARD_TEXT_LIMIT);
	return out;
}

static int webhook_post(const struct forward_config *cfg, const char *sender,
			const char *text, const char *id, int64_t stamp)
{
	J *body = json_object_new_object();
	string(body, "device", "sy108");
	string(body, "sender", sender);
	string(body, "text", text);
	string(body, "id", id);
	integer(body, "timestamp", stamp);
	char *payload = strdup(json_object_to_json_string_ext(body, JSON_C_TO_STRING_PLAIN));
	json_object_put(body);
	if (!payload)
		return errorf(CELL_SYSTEM, "SMS forwarding allocation failed");

	char authorization[300];
	const char *argv[16];
	size_t n = 0;
	/* execv() does not search PATH, so the packaged curl is absolute. */
	argv[n++] = "/usr/bin/curl";
	argv[n++] = "-sS";
	argv[n++] = "--fail";
	argv[n++] = "--max-time";
	argv[n++] = "15";
	argv[n++] = "-X";
	argv[n++] = "POST";
	argv[n++] = "-H";
	argv[n++] = "Content-Type: application/json";
	if (cfg->token[0]) {
		snprintf(authorization, sizeof(authorization), "Authorization: Bearer %.250s",
			 cfg->token);
		argv[n++] = "-H";
		argv[n++] = authorization;
	}
	argv[n++] = "--data-binary";
	argv[n++] = payload;
	argv[n++] = cfg->webhook;
	argv[n] = NULL;

	char *out = NULL;
	int rc = command_run(argv, NULL, 20000, 256, &out);
	free(out);
	free(payload);
	return rc < 0 ? -1 : 0;
}

static bool row_in_group(J *row, J *message)
{
	J *ids = get(message, "part_ids");
	if (!ids)
		return text_equal(str(row, "id"), str(message, "id"));
	for (size_t i = 0; i < json_object_array_length(ids); i++)
		if (text_equal(str(row, "id"),
			       json_object_get_string(json_object_array_get_idx(ids, i))))
			return true;
	return false;
}

static void mark_ok(J *rows, J *message, bool number)
{
	int64_t now = (int64_t)time(NULL);
	for (size_t i = 0; i < json_object_array_length(rows); i++) {
		J *row = json_object_array_get_idx(rows, i);
		if (!row_in_group(row, message))
			continue;
		if (number) {
			integer(row, "forward_number_at", now);
			string(row, "forward_number_error", NULL);
		} else {
			integer(row, "forward_webhook_at", now);
			string(row, "forward_webhook_error", NULL);
		}
	}
}

static void mark_error(J *rows, J *message, bool number, int attempts, const char *error)
{
	for (size_t i = 0; i < json_object_array_length(rows); i++) {
		J *row = json_object_array_get_idx(rows, i);
		if (!row_in_group(row, message))
			continue;
		if (number)
			string(row, "forward_number_error", error);
		else
			string(row, "forward_webhook_error", error);
		integer(row, "forward_attempts", attempts);
	}
}

/* A message is done only when every configured target has delivered once. */
static void settle(J *rows, J *message, const struct forward_config *cfg)
{
	int64_t now = (int64_t)time(NULL);
	for (size_t i = 0; i < json_object_array_length(rows); i++) {
		J *row = json_object_array_get_idx(rows, i);
		if (!row_in_group(row, message))
			continue;
		int attempts = json_object_get_int(get(row, "forward_attempts"));
		bool number_done = !cfg->number[0] || get(row, "forward_number_at");
		bool webhook_done = !cfg->webhook[0] || get(row, "forward_webhook_at");
		if (number_done && webhook_done) {
			integer(row, "forwarded_at", now);
			string(row, "forward_state", "done");
		} else if (attempts >= FORWARD_MAX_ATTEMPTS) {
			string(row, "forward_state", "failed");
		} else {
			string(row, "forward_state", "pending");
		}
	}
}

int sms_forward_pending(struct controller *c)
{
	struct forward_config cfg;
	if (config_load(&cfg) < 0)
		return -1;
	if (!cfg.enabled || (!cfg.number[0] && !cfg.webhook[0]))
		return 0;

	J *data = sms_store_load();
	if (!data)
		return -1;
	J *rows = get(data, "inbox");
	J *messages = sms_inbox(rows);
	if (!messages) {
		json_object_put(data);
		return -1;
	}

	bool dirty = false;
	for (size_t i = 0; i < json_object_array_length(messages); i++) {
		J *message = json_object_array_get_idx(messages, i);
		if (!text_equal(str(message, "kind"), "received") || get(message, "forwarded_at"))
			continue;
		/* A partially received concatenated SMS is forwarded once complete. */
		J *concat = get(message, "concat");
		if (concat && !json_object_get_boolean(get(concat, "complete")))
			continue;
		/* Each target is tracked separately: a failed webhook must not
		 * replay an already delivered phone relay. */
		bool want_number = cfg.number[0] && !get(message, "forward_number_at");
		bool want_webhook = cfg.webhook[0] && !get(message, "forward_webhook_at");
		if (!want_number && !want_webhook)
			continue;
		const char *peer = str(message, "peer"), *text = str(message, "text");
		if (!peer_match(cfg.peers, peer) || !keyword_match(cfg.keywords, text))
			continue;
		int attempts = json_object_get_int(get(message, "forward_attempts"));
		if (attempts >= FORWARD_MAX_ATTEMPTS)
			continue;

		char *payload = forward_text(&cfg, peer, text);
		if (!payload) {
			json_object_put(messages);
			json_object_put(data);
			return errorf(CELL_SYSTEM, "SMS forwarding allocation failed");
		}
		if (want_number) {
			char request[33];
			J *args = json_object_new_object();
			string(args, "number", cfg.number);
			string(args, "text", payload);
			if (!random_hex(request, 16)) {
				string(args, "request_id", request);
				J *result = sms_execute(c, "sms_send", args);
				if (result) {
					mark_ok(rows, message, true);
					json_object_put(result);
				} else {
					mark_error(rows, message, true, attempts + 1, cell_error);
				}
			} else {
				mark_error(rows, message, true, attempts + 1,
					   "Cannot allocate request identifier");
			}
			json_object_put(args);
		}
		if (want_webhook) {
			int64_t stamp = json_object_get_int(get(message, "timestamp"));
			if (webhook_post(&cfg, peer ? peer : "", payload, str(message, "id"),
					 stamp ? stamp : (int64_t)time(NULL)) < 0)
				mark_error(rows, message, false, attempts + 1, cell_error);
			else
				mark_ok(rows, message, false);
		}
		settle(rows, message, &cfg);
		free(payload);
		dirty = true;
	}
	json_object_put(messages);
	int rc = dirty ? sms_store_save(data) : 0;
	json_object_put(data);
	return rc;
}
