/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Supported PAL devices per target, chosen by the ALSA sound card name the
 * way PAL chooses its own per-target files.  See pw-pal-target.h.
 */

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <spa/utils/json.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <pipewire/impl.h>

#include "pw-pal-card.h"
#include "pw-pal-target.h"

PW_LOG_TOPIC_STATIC(target_log_topic, "log:pw-pal-target");
#define PW_LOG_TOPIC_DEFAULT target_log_topic

#define SECTION_NAME		"pal.targets"
#define DEFAULT_ENTRY		"default"
#define DEFAULT_ASOUND_DIR	"/proc/asound"
/* PAL looks at sound cards 0 to MAX_SND_CARD - 1 */
#define MAX_SND_CARD		10

/* ------------------------------------------------------------------ */
/* the sound card name                                                 */
/* ------------------------------------------------------------------ */

void pw_pal_target_keys(const char *sound_card, char *key, char *key_wo_variant,
		size_t size)
{
	char *copy, *tmp = NULL, *sub;
	size_t l;

	if (size == 0)
		return;
	key[0] = key_wo_variant[0] = '\0';

	copy = strdup(sound_card);
	if (copy == NULL)
		return;

	/* ResourceManager::getFileNameExtn: parts up to the first "snd..." */
	sub = strtok_r(copy, "-", &tmp);
	if (sub == NULL)
		goto out;
	snprintf(key, size, "%s", sub);

	while ((sub = strtok_r(NULL, "-", &tmp)) != NULL) {
		if (strncmp(sub, "snd", strlen("snd")) == 0)
			break;
		snprintf(key_wo_variant, size, "%s", key);
		l = strlen(key);
		snprintf(key + l, size - l, "_%s", sub);
	}
out:
	free(copy);
}

int pw_pal_target_read_sound_card(const char *asound_dir, char *name, size_t size)
{
	char path[PATH_MAX], line[256];
	FILE *f;
	int res = -ENODEV;

	if (asound_dir == NULL)
		asound_dir = DEFAULT_ASOUND_DIR;

	snprintf(path, sizeof(path), "%s/cards", asound_dir);
	if ((f = fopen(path, "re")) == NULL)
		return -errno;

	/*
	 * " 0 [id             ]: driver - Short Name"
	 * "                      Long Name"
	 * The second line of each card is skipped because it does not start
	 * with a card number followed by '['.
	 */
	while (fgets(line, sizeof(line), f) != NULL) {
		char *p = line, *end, *n;
		long idx;

		idx = strtol(p, &end, 10);
		if (end == p || idx < 0 || idx >= MAX_SND_CARD)
			continue;
		p = end;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p != '[')
			continue;
		if ((p = strchr(p, ']')) == NULL || (p = strstr(p, " - ")) == NULL)
			continue;
		n = p + strlen(" - ");

		/* PAL ignores USB sound cards */
		snprintf(path, sizeof(path), "%s/card%ld/usbid", asound_dir, idx);
		if (access(path, F_OK) == 0)
			continue;

		n[strcspn(n, "\r\n")] = '\0';
		end = n + strlen(n);
		while (end > n && (end[-1] == ' ' || end[-1] == '\t'))
			*--end = '\0';
		if (*n == '\0')
			continue;
		snprintf(name, size, "%s", n);
		res = 0;
		break;
	}
	fclose(f);
	return res;
}

/* ------------------------------------------------------------------ */
/* the pal.targets section                                             */
/* ------------------------------------------------------------------ */

/* does the string or array of strings 'val' contain 'key'? */
static int target_has_key(const char *val, int len, const char *key)
{
	char buf[PW_PAL_TARGET_KEY_MAX];
	struct spa_json it[2];
	const char *v;
	int l;

	if (spa_json_is_array(val, len)) {
		spa_json_init(&it[0], val, len);
		if (spa_json_enter_array(&it[0], &it[1]) <= 0)
			return -EINVAL;
		while ((l = spa_json_next(&it[1], &v)) > 0) {
			if (spa_json_parse_stringn(v, l, buf, sizeof(buf)) > 0 &&
			    spa_streq(buf, key))
				return 1;
		}
		return l < 0 ? -EINVAL : 0;
	}
	if (spa_json_parse_stringn(val, len, buf, sizeof(buf)) <= 0)
		return -EINVAL;
	return spa_streq(buf, key);
}

static int add_device(struct pw_pal_target *t, pal_device_id_t id)
{
	uint32_t i;

	for (i = 0; i < t->n_devices; i++)
		if (t->devices[i] == id)
			return 0;
	if (t->n_devices >= PW_PAL_TARGET_MAX_DEVICES)
		return -ENOSPC;
	t->devices[t->n_devices++] = id;
	return 0;
}

static int parse_devices(const char *val, int len, struct pw_pal_target *t)
{
	struct spa_json it[2];
	const char *v;
	int l, res;

	spa_json_init(&it[0], val, len);
	if (spa_json_enter_array(&it[0], &it[1]) <= 0)
		return -EINVAL;

	while ((l = spa_json_next(&it[1], &v)) > 0) {
		pal_device_id_t id;

		if (pw_pal_device_from_string(v, l, &id) < 0) {
			/*
			 * Not a device the card has routes for.  A list copied
			 * from PAL's XML has many of those, so this is not an
			 * error.  A typo shows up as a skipped route.
			 */
			pw_log_debug("device %.*s is not used by any route of the card",
					l, v);
			continue;
		}
		if ((res = add_device(t, id)) < 0)
			return res;
	}
	return l < 0 ? -EINVAL : 0;
}

/* returns 1 and fills 't' if this entry names 'key', 0 if not */
static int parse_entry(const char *val, int len, const char *key,
		struct pw_pal_target *t)
{
	struct spa_json it[2];
	const char *v, *devices = NULL;
	char k[PW_PAL_TARGET_KEY_MAX];
	int l, devices_len = 0, res;
	bool match = false;

	spa_json_init(&it[0], val, len);
	if (spa_json_enter_object(&it[0], &it[1]) <= 0)
		return -EINVAL;

	while (spa_json_get_string(&it[1], k, sizeof(k)) > 0) {
		if ((l = spa_json_next(&it[1], &v)) <= 0)
			return -EINVAL;
		if (spa_json_is_container(v, l))
			l = spa_json_container_len(&it[1], v, l);

		if (spa_streq(k, "target")) {
			if ((res = target_has_key(v, l, key)) < 0)
				return res;
			if (res > 0)
				match = true;
		} else if (spa_streq(k, "devices")) {
			devices = v;
			devices_len = l;
		} else {
			pw_log_warn("ignoring unknown key '%s' in a %s entry", k, SECTION_NAME);
		}
	}
	if (!match)
		return 0;

	if (devices == NULL || !spa_json_is_array(devices, devices_len)) {
		pw_log_error("the %s entry for '%s' needs a devices array", SECTION_NAME, key);
		return -EINVAL;
	}
	if ((res = parse_devices(devices, devices_len, t)) < 0) {
		pw_log_error("the %s entry for '%s' has an invalid devices list: %s",
				SECTION_NAME, key, spa_strerror(res));
		return res;
	}
	return 1;
}

int pw_pal_target_select(const char *section, size_t len, const char *key,
		struct pw_pal_target *t)
{
	struct spa_json it[2];
	const char *v;
	int l, res;

	PW_LOG_TOPIC_INIT(target_log_topic);

	spa_json_init(&it[0], section, len);
	if (spa_json_enter_array(&it[0], &it[1]) <= 0) {
		pw_log_error("%s must be an array of entries", SECTION_NAME);
		return -EINVAL;
	}
	while ((l = spa_json_next(&it[1], &v)) > 0) {
		struct pw_pal_target found;

		if (!spa_json_is_object(v, l)) {
			pw_log_error("%s entries must be objects", SECTION_NAME);
			return -EINVAL;
		}
		l = spa_json_container_len(&it[1], v, l);

		memset(&found, 0, sizeof(found));
		if ((res = parse_entry(v, l, key, &found)) < 0)
			return res;
		if (res > 0) {
			t->filter = true;
			snprintf(t->key, sizeof(t->key), "%s", key);
			memcpy(t->devices, found.devices, sizeof(t->devices));
			t->n_devices = found.n_devices;
			return 1;
		}
	}
	if (l < 0) {
		pw_log_error("%s is malformed", SECTION_NAME);
		return -EINVAL;
	}
	return 0;
}

struct section_data {
	const char *key;
	struct pw_pal_target *t;
	uint32_t n_sections;
};

static int count_section(void *data, const char *location, const char *section,
		const char *str, size_t len)
{
	struct section_data *d = data;

	d->n_sections++;
	return 0;
}

static int select_section(void *data, const char *location, const char *section,
		const char *str, size_t len)
{
	struct section_data *d = data;
	int res = pw_pal_target_select(str, len, d->key, d->t);

	if (res < 0)
		pw_log_error("%s in %s is invalid", SECTION_NAME, location ? location : "?");
	return res;
}

int pw_pal_target_load(struct pw_context *context, const char *sound_card,
		struct pw_pal_target *t)
{
	struct section_data d = { .t = t };
	char key[PW_PAL_TARGET_KEY_MAX], key_wo_variant[PW_PAL_TARGET_KEY_MAX];
	const char *candidates[3];
	uint32_t i, n = 0;
	int res;

	PW_LOG_TOPIC_INIT(target_log_topic);

	memset(t, 0, sizeof(*t));

	pw_context_conf_section_for_each(context, SECTION_NAME, count_section, &d);
	if (d.n_sections == 0) {
		pw_log_info("no %s configured: every route of the card is accepted",
				SECTION_NAME);
		return 0;
	}

	if (sound_card != NULL && sound_card[0] != '\0') {
		snprintf(t->sound_card, sizeof(t->sound_card), "%s", sound_card);
	} else if ((res = pw_pal_target_read_sound_card(NULL, t->sound_card,
					sizeof(t->sound_card))) < 0) {
		pw_log_warn("can't read the sound card name: %s", spa_strerror(res));
		t->sound_card[0] = '\0';
	}

	/* the same order PAL uses for its files, then the catch-all entry */
	key[0] = key_wo_variant[0] = '\0';
	if (t->sound_card[0] != '\0')
		pw_pal_target_keys(t->sound_card, key, key_wo_variant, sizeof(key));
	if (key[0] != '\0')
		candidates[n++] = key;
	if (key_wo_variant[0] != '\0')
		candidates[n++] = key_wo_variant;
	candidates[n++] = DEFAULT_ENTRY;

	for (i = 0; i < n; i++) {
		d.key = candidates[i];
		res = pw_context_conf_section_for_each(context, SECTION_NAME,
				select_section, &d);
		if (res < 0)
			return res;
		if (res > 0)
			break;
	}
	if (i == n) {
		char tried[3 * (PW_PAL_TARGET_KEY_MAX + 4)] = "";

		for (i = 0; i < n; i++)
			snprintf(tried + strlen(tried), sizeof(tried) - strlen(tried),
					"%s'%s'", i ? ", " : "", candidates[i]);
		if (t->sound_card[0] == '\0')
			pw_log_warn("%s has no '%s' entry and the sound card name is unknown: "
					"every route of the card is accepted", SECTION_NAME,
					DEFAULT_ENTRY);
		else
			pw_log_warn("%s has no entry for sound card '%s' (tried %s): "
					"every route of the card is accepted", SECTION_NAME,
					t->sound_card, tried);
		return 0;
	}
	pw_log_info("sound card '%s': using the %s entry '%s' with %u supported PAL device(s)",
			t->sound_card, SECTION_NAME, t->key, t->n_devices);
	return 0;
}

bool pw_pal_target_supports(const struct pw_pal_target *t, pal_device_id_t id)
{
	uint32_t i;

	if (!t->filter)
		return true;
	for (i = 0; i < t->n_devices; i++)
		if (t->devices[i] == id)
			return true;
	return false;
}
