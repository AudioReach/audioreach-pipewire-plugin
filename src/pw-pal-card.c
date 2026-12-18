/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PAL card: an in-process SPA device that publishes the PAL endpoints as
 * standard Profile/Route parameters.
 *
 *  - The card has a single profile.  Every PAL node (one per PAL stream type)
 *    is one logical device of that profile, identified by card.profile.device.
 *  - Every route is a port (Speaker, Headphones, HDMI, ...).  It lists the
 *    logical devices it can serve and the PAL device ids behind it.
 *  - Jack detection only changes the availability of a route.  Picking the
 *    route is up to the session manager (or any client calling
 *    set_param(Route)).  The card itself only moves a device away from a
 *    route that has just become unavailable.
 *  - Moving a device to another route calls back into the PAL node, which
 *    redirects the open PAL stream with pal_stream_set_device().  The
 *    PipeWire node and its links are not touched, so streams survive.
 *
 * All entry points run on the main loop; the PAL node serialises against its
 * own threads.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include <spa/utils/json.h>
#include <spa/utils/string.h>
#include <spa/utils/result.h>
#include <spa/utils/list.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <spa/pod/filter.h>
#include <spa/param/param.h>
#include <spa/param/route.h>
#include <spa/param/props.h>
#include <spa/monitor/device.h>
#include <spa/monitor/utils.h>
#include <pipewire/impl.h>
#include <pipewire/keys.h>
#include <PalApi.h>
#include <PalDefs.h>

#include "pw-pal-card.h"
#include "pw-pal-target.h"

PW_LOG_TOPIC_STATIC(card_log_topic, "log:pw-pal-card");
#define PW_LOG_TOPIC_DEFAULT card_log_topic

#define DEV_INPUT_DIR	"/dev/input"
#define FILE_PREFIX	"event"

#define MAX_ROUTES	32
#define MAX_DEVICES	16	/* logical devices (card.profile.device) */
#define MAX_NAME	64
#define MAX_DESCRIPTION	128

#define BITS_PER_BYTE	8
#define SW_BYTES	((SW_MAX + BITS_PER_BYTE) / BITS_PER_BYTE)
#define SW_BIT(bit, array) \
	(((array)[(bit) / BITS_PER_BYTE] >> ((bit) % BITS_PER_BYTE)) & 1)

/* The single profile of the card */
#define PROFILE_INDEX	0
#define PROFILE_NAME	"default"

/* bit per tracked evdev switch */
#define JACK_HEADPHONE	(1u << 0)
#define JACK_LINEOUT	(1u << 1)
#define JACK_MICROPHONE	(1u << 2)

enum {
	IDX_EnumProfile,
	IDX_Profile,
	IDX_EnumRoute,
	IDX_Route,
	N_PARAMS
};

struct card;

struct jack {
	struct spa_list link;
	struct card *card;
	char name[MAX_NAME];
	int fd;
	struct spa_source *source;
	uint32_t state;		/* JACK_* bits that are currently set */
};

struct route {
	char name[MAX_NAME];
	char description[MAX_DESCRIPTION];
	char type[MAX_NAME];	/* port.type, optional */
	enum spa_direction direction;
	uint32_t priority;
	uint32_t available;	/* enum spa_param_availability */

	pal_device_id_t pal[PW_PAL_CARD_MAX_PAL_DEVICES];
	uint32_t n_pal;

	uint32_t devices[MAX_DEVICES];	/* logical devices served */
	uint32_t n_devices;

	struct jack *jack;
	uint32_t jack_mask;	/* JACK_* bits that make the route available */
	bool pal_connection;	/* tell PAL when the endpoint (dis)appears */
	bool pal_connected;	/* last state given to PAL */
};

struct device {
	bool declared;		/* some route lists it, even one the target dropped */
	bool used;
	enum spa_direction direction;
	uint32_t route;		/* active route, SPA_ID_INVALID if none */
	bool save;
	struct pw_pal_card_binding *binding;
};

struct card {
	struct spa_list link;

	struct pw_context *context;
	struct pw_impl_module *module;
	struct spa_hook module_listener;

	struct pw_properties *props;
	struct pw_impl_device *device;
	struct spa_hook device_listener;
	struct spa_device spa;
	struct spa_hook_list hooks;
	struct spa_device_info info;
	struct spa_param_info params[N_PARAMS];
	uint64_t info_all;

	/* the PAL devices this target supports, see pw-pal-target.h */
	struct pw_pal_target target;

	struct route routes[MAX_ROUTES];
	uint32_t n_routes;
	struct device devs[MAX_DEVICES];
	struct spa_list jacks;

	/* a route chosen for one device is chosen for all that can use it */
	bool sync_routes;
};

struct pw_pal_card_binding {
	struct spa_list link;	/* in 'bindings' */
	struct card *card;	/* NULL once the card is gone */
	uint32_t device;
	const struct pw_pal_card_node_ops *ops;
	void *data;
};

static struct spa_list cards = { &cards, &cards };
/* every live binding, to validate the pointer of a message from another thread */
static struct spa_list bindings = { &bindings, &bindings };

static const struct {
	const char *name;
	pal_device_id_t id;
} pal_devices[] = {
	{ "OUT_HANDSET",		PAL_DEVICE_OUT_HANDSET },
	{ "OUT_SPEAKER",		PAL_DEVICE_OUT_SPEAKER },
	{ "OUT_WIRED_HEADSET",		PAL_DEVICE_OUT_WIRED_HEADSET },
	{ "OUT_WIRED_HEADPHONE",	PAL_DEVICE_OUT_WIRED_HEADPHONE },
	{ "OUT_LINE",			PAL_DEVICE_OUT_LINE },
	{ "OUT_AUX_DIGITAL",		PAL_DEVICE_OUT_AUX_DIGITAL },
	{ "OUT_AUX_DIGITAL_1",		PAL_DEVICE_OUT_AUX_DIGITAL_1 },
	{ "OUT_HDMI",			PAL_DEVICE_OUT_HDMI },
	{ "OUT_USB_HEADSET",		PAL_DEVICE_OUT_USB_HEADSET },
	{ "IN_HANDSET_MIC",		PAL_DEVICE_IN_HANDSET_MIC },
	{ "IN_SPEAKER_MIC",		PAL_DEVICE_IN_SPEAKER_MIC },
	{ "IN_WIRED_HEADSET",		PAL_DEVICE_IN_WIRED_HEADSET },
	{ "IN_AUX_DIGITAL",		PAL_DEVICE_IN_AUX_DIGITAL },
	{ "IN_USB_HEADSET",		PAL_DEVICE_IN_USB_HEADSET },
};

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static int pal_device_is_output(pal_device_id_t id);

int pw_pal_device_from_string(const char *str, int len, pal_device_id_t *id)
{
	char buf[MAX_NAME];
	size_t i;
	int num;

	if (spa_json_parse_stringn(str, len, buf, sizeof(buf)) <= 0)
		return -EINVAL;

	if (spa_strstartswith(buf, "PAL_DEVICE_"))
		memmove(buf, buf + strlen("PAL_DEVICE_"),
				strlen(buf) - strlen("PAL_DEVICE_") + 1);

	for (i = 0; i < SPA_N_ELEMENTS(pal_devices); i++) {
		if (spa_streq(buf, pal_devices[i].name)) {
			*id = pal_devices[i].id;
			return 0;
		}
	}
	/* a raw PAL device id */
	if (spa_json_parse_int(str, len, &num) > 0 && num > 0 &&
	    pal_device_is_output((pal_device_id_t)num) >= 0) {
		*id = (pal_device_id_t)num;
		return 0;
	}
	return -EINVAL;
}

/* 1 = output, 0 = input, -1 = not a PAL device id */
static int pal_device_is_output(pal_device_id_t id)
{
	if (id > PAL_DEVICE_NONE && id < PAL_DEVICE_OUT_MAX)
		return 1;
	if (id > PAL_DEVICE_IN_MIN && id < PAL_DEVICE_IN_MAX)
		return 0;
	return -1;
}

/* the name of a PAL device for log messages, NULL if the table lacks it */
static const char *pal_device_name(pal_device_id_t id)
{
	size_t i;

	for (i = 0; i < SPA_N_ELEMENTS(pal_devices); i++)
		if (pal_devices[i].id == id)
			return pal_devices[i].name;
	return NULL;
}

/* Call cb(key, value, len) for each member of the object in s. */
static int json_foreach_object(const char *s, int slen,
		int (*cb)(void *data, const char *key, const char *val, int len),
		void *data)
{
	struct spa_json it[2];
	char key[MAX_NAME];
	const char *val;
	int len, res;

	spa_json_init(&it[0], s, slen);
	if (spa_json_enter_object(&it[0], &it[1]) <= 0)
		return -EINVAL;

	while (spa_json_get_string(&it[1], key, sizeof(key)) > 0) {
		if ((len = spa_json_next(&it[1], &val)) <= 0)
			return -EINVAL;
		if (spa_json_is_container(val, len))
			len = spa_json_container_len(&it[1], val, len);
		if ((res = cb(data, key, val, len)) < 0)
			return res;
	}
	return 0;
}

/* Call cb(value, len) for each element of the array in s. */
static int json_foreach_array(const char *s, int slen,
		int (*cb)(void *data, const char *val, int len), void *data)
{
	struct spa_json it[2];
	const char *val;
	int len, res;

	spa_json_init(&it[0], s, slen);
	if (spa_json_enter_array(&it[0], &it[1]) <= 0)
		return -EINVAL;

	while ((len = spa_json_next(&it[1], &val)) > 0) {
		if (spa_json_is_container(val, len))
			len = spa_json_container_len(&it[1], val, len);
		if ((res = cb(data, val, len)) < 0)
			return res;
	}
	return len < 0 ? -EINVAL : 0;
}

static bool route_serves(const struct route *r, uint32_t device)
{
	uint32_t i;

	for (i = 0; i < r->n_devices; i++)
		if (r->devices[i] == device)
			return true;
	return false;
}

/* Best route for a device: highest priority that is not unavailable. */
static uint32_t find_best_route(struct card *card, uint32_t device, uint32_t skip)
{
	uint32_t i, best = SPA_ID_INVALID;

	for (i = 0; i < card->n_routes; i++) {
		struct route *r = &card->routes[i];

		if (i == skip || !route_serves(r, device) ||
		    r->available == SPA_PARAM_AVAILABILITY_no)
			continue;
		if (best == SPA_ID_INVALID || r->priority > card->routes[best].priority)
			best = i;
	}
	return best;
}

static uint32_t find_route_by_name(struct card *card, const char *name)
{
	uint32_t i;

	for (i = 0; i < card->n_routes; i++)
		if (spa_streq(card->routes[i].name, name))
			return i;
	return SPA_ID_INVALID;
}

/* ------------------------------------------------------------------ */
/* configuration                                                      */
/* ------------------------------------------------------------------ */

struct route_parse {
	struct route *route;
	bool have_name, have_direction, have_pal, have_devices;
	int jack_switch;	/* JACK_* bit from jack.switch or 0 */
	char jack_name[MAX_NAME];
};

static int parse_pal_device(void *data, const char *val, int len)
{
	struct route *r = data;
	pal_device_id_t id;

	if (r->n_pal >= PW_PAL_CARD_MAX_PAL_DEVICES)
		return -ENOSPC;
	if (pw_pal_device_from_string(val, len, &id) < 0)
		return -EINVAL;
	r->pal[r->n_pal++] = id;
	return 0;
}

static int parse_device_index(void *data, const char *val, int len)
{
	struct route *r = data;
	int idx;

	if (r->n_devices >= MAX_DEVICES)
		return -ENOSPC;
	if (spa_json_parse_int(val, len, &idx) <= 0 || idx < 0 || idx >= MAX_DEVICES)
		return -EINVAL;
	r->devices[r->n_devices++] = idx;
	return 0;
}

static int parse_route_member(void *data, const char *key, const char *val, int len)
{
	struct route_parse *p = data;
	struct route *r = p->route;
	char buf[MAX_DESCRIPTION];
	int num;
	bool b;

	if (spa_streq(key, "name")) {
		if (spa_json_parse_stringn(val, len, r->name, sizeof(r->name)) <= 0)
			return -EINVAL;
		p->have_name = true;
	} else if (spa_streq(key, "description")) {
		if (spa_json_parse_stringn(val, len, r->description, sizeof(r->description)) <= 0)
			return -EINVAL;
	} else if (spa_streq(key, "type")) {
		if (spa_json_parse_stringn(val, len, r->type, sizeof(r->type)) <= 0)
			return -EINVAL;
	} else if (spa_streq(key, "direction")) {
		if (spa_json_parse_stringn(val, len, buf, sizeof(buf)) <= 0)
			return -EINVAL;
		if (spa_streq(buf, "output"))
			r->direction = SPA_DIRECTION_OUTPUT;
		else if (spa_streq(buf, "input"))
			r->direction = SPA_DIRECTION_INPUT;
		else
			return -EINVAL;
		p->have_direction = true;
	} else if (spa_streq(key, "priority")) {
		if (spa_json_parse_int(val, len, &num) <= 0 || num < 0)
			return -EINVAL;
		r->priority = num;
	} else if (spa_streq(key, "devices")) {
		if (json_foreach_array(val, len, parse_device_index, r) < 0 || r->n_devices == 0)
			return -EINVAL;
		p->have_devices = true;
	} else if (spa_streq(key, "pal.device")) {
		if (spa_json_is_array(val, len)) {
			if (json_foreach_array(val, len, parse_pal_device, r) < 0)
				return -EINVAL;
		} else if (parse_pal_device(r, val, len) < 0) {
			return -EINVAL;
		}
		p->have_pal = r->n_pal > 0;
	} else if (spa_streq(key, "pal.connection")) {
		if (spa_json_parse_bool(val, len, &b) <= 0)
			return -EINVAL;
		r->pal_connection = b;
	} else if (spa_streq(key, "jack")) {
		if (spa_json_parse_stringn(val, len, p->jack_name, sizeof(p->jack_name)) <= 0)
			return -EINVAL;
	} else if (spa_streq(key, "jack.switch")) {
		if (spa_json_parse_stringn(val, len, buf, sizeof(buf)) <= 0)
			return -EINVAL;
		if (spa_streq(buf, "headphone"))
			p->jack_switch = JACK_HEADPHONE;
		else if (spa_streq(buf, "lineout"))
			p->jack_switch = JACK_LINEOUT;
		else if (spa_streq(buf, "microphone"))
			p->jack_switch = JACK_MICROPHONE;
		else
			return -EINVAL;
	} else {
		pw_log_warn("ignoring unknown route key '%s'", key);
	}
	return 0;
}

static struct jack *card_get_jack(struct card *card, const char *name)
{
	struct jack *j;

	spa_list_for_each(j, &card->jacks, link)
		if (spa_streq(j->name, name))
			return j;

	j = calloc(1, sizeof(*j));
	if (j == NULL)
		return NULL;
	j->card = card;
	j->fd = -1;
	snprintf(j->name, sizeof(j->name), "%s", name);
	spa_list_append(&card->jacks, &j->link);
	return j;
}

static int parse_route(void *data, const char *val, int len)
{
	struct card *card = data;
	struct route *r;
	struct route_parse p;
	uint32_t i, k;
	int res;

	if (card->n_routes >= MAX_ROUTES) {
		pw_log_error("too many routes, the limit is %d", MAX_ROUTES);
		return -ENOSPC;
	}
	r = &card->routes[card->n_routes];
	spa_zero(p);
	p.route = r;
	r->priority = 100;
	r->available = SPA_PARAM_AVAILABILITY_yes;

	if ((res = json_foreach_object(val, len, parse_route_member, &p)) < 0) {
		pw_log_error("invalid route #%u in card.routes: %s",
				card->n_routes, spa_strerror(res));
		return res;
	}
	if (!p.have_name || !p.have_direction || !p.have_pal || !p.have_devices) {
		pw_log_error("route #%u needs name, direction, devices and pal.device",
				card->n_routes);
		return -EINVAL;
	}
	if (r->description[0] == '\0')
		snprintf(r->description, sizeof(r->description), "%s", r->name);
	if (find_route_by_name(card, r->name) != SPA_ID_INVALID) {
		pw_log_error("duplicate route name '%s'", r->name);
		return -EEXIST;
	}
	for (i = 0; i < r->n_pal; i++) {
		int out = pal_device_is_output(r->pal[i]);
		if (out >= 0 && out != (r->direction == SPA_DIRECTION_OUTPUT)) {
			pw_log_error("route '%s': pal.device %u does not match its direction",
					r->name, r->pal[i]);
			return -EINVAL;
		}
	}

	for (i = 0; i < r->n_devices; i++)
		card->devs[r->devices[i]].declared = true;

	/*
	 * Only the routes whose PAL devices this target supports are published.
	 * The slot is cleared and left unused, so the route has no jack, no
	 * logical device and no entry in EnumRoute.
	 */
	for (i = 0; i < r->n_pal; i++) {
		if (!pw_pal_target_supports(&card->target, r->pal[i])) {
			char num[16];
			const char *dev = pal_device_name(r->pal[i]);

			if (dev == NULL) {
				snprintf(num, sizeof(num), "id %u", r->pal[i]);
				dev = num;
			}
			pw_log_info("route '%s' skipped: PAL device %s is not supported on "
					"sound card '%s' (pal.targets entry '%s')", r->name, dev,
					card->target.sound_card, card->target.key);
			memset(r, 0, sizeof(*r));
			return 0;
		}
	}

	for (i = 0; i < r->n_devices; i++) {
		struct device *d = &card->devs[r->devices[i]];
		for (k = 0; k < i; k++)
			if (r->devices[k] == r->devices[i])
				return -EINVAL;
		if (d->used && d->direction != r->direction) {
			pw_log_error("route '%s': device %u is used in both directions",
					r->name, r->devices[i]);
			return -EINVAL;
		}
		d->used = true;
		d->direction = r->direction;
	}

	if (p.jack_name[0] != '\0') {
		r->jack = card_get_jack(card, p.jack_name);
		if (r->jack == NULL)
			return -ENOMEM;
		if (p.jack_switch)
			r->jack_mask = p.jack_switch;
		else if (r->direction == SPA_DIRECTION_OUTPUT)
			r->jack_mask = JACK_HEADPHONE | JACK_LINEOUT;
		else
			r->jack_mask = JACK_MICROPHONE;
		/* until the jack state is known the endpoint is not there */
		r->available = SPA_PARAM_AVAILABILITY_no;
	}
	card->n_routes++;
	return 0;
}

/* ------------------------------------------------------------------ */
/* PAL                                                                */
/* ------------------------------------------------------------------ */

static void route_notify_pal(struct route *r, bool connected)
{
	uint32_t i;
	int res;

	if (!r->pal_connection || r->pal_connected == connected)
		return;

	for (i = 0; i < r->n_pal; i++) {
		pal_param_device_connection_t dc;

		memset(&dc, 0, sizeof(dc));
		dc.id = r->pal[i];
		dc.connection_state = connected;
		res = pal_set_param(PAL_PARAM_ID_DEVICE_CONNECTION, &dc, sizeof(dc));
		if (res)
			pw_log_warn("route '%s': PAL device connection (id %u, %d) failed: %d",
					r->name, r->pal[i], connected, res);
		else
			pw_log_info("route '%s': PAL device %u %s", r->name, r->pal[i],
					connected ? "connected" : "disconnected");
	}
	r->pal_connected = connected;
}

/* ------------------------------------------------------------------ */
/* device info and params                                             */
/* ------------------------------------------------------------------ */

static void emit_info(struct card *card, bool full)
{
	uint64_t old = full ? card->info.change_mask : 0;
	uint32_t i;

	if (full)
		card->info.change_mask = card->info_all;
	if (card->info.change_mask) {
		card->info.props = &card->props->dict;
		if (card->info.change_mask & SPA_DEVICE_CHANGE_MASK_PARAMS) {
			for (i = 0; i < N_PARAMS; i++) {
				struct spa_param_info *p = &card->params[i];
				/* a serial flip tells the clients to re-enumerate */
				if (p->user > 0) {
					p->flags ^= SPA_PARAM_INFO_SERIAL;
					p->user = 0;
				}
			}
		}
		spa_device_emit_info(&card->hooks, &card->info);
		card->info.change_mask = old;
	}
}

static void params_changed(struct card *card, bool enum_route, bool route)
{
	if (enum_route)
		card->params[IDX_EnumRoute].user++;
	if (route)
		card->params[IDX_Route].user++;
	card->info.change_mask |= SPA_DEVICE_CHANGE_MASK_PARAMS;
}

static struct spa_pod *build_profile(struct card *card, struct spa_pod_builder *b,
		uint32_t id, bool current)
{
	struct spa_pod_frame f[2];
	uint32_t i, n_capture = 0, n_playback = 0, n_classes;
	uint32_t capture[MAX_DEVICES], playback[MAX_DEVICES];

	for (i = 0; i < MAX_DEVICES; i++) {
		if (!card->devs[i].used)
			continue;
		if (card->devs[i].direction == SPA_DIRECTION_OUTPUT)
			playback[n_playback++] = i;
		else
			capture[n_capture++] = i;
	}
	n_classes = (n_capture > 0) + (n_playback > 0);

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_ParamProfile, id);
	spa_pod_builder_add(b,
		SPA_PARAM_PROFILE_index, SPA_POD_Int(PROFILE_INDEX),
		SPA_PARAM_PROFILE_name, SPA_POD_String(PROFILE_NAME),
		SPA_PARAM_PROFILE_description, SPA_POD_String("Default"),
		SPA_PARAM_PROFILE_priority, SPA_POD_Int(100),
		SPA_PARAM_PROFILE_available, SPA_POD_Id(SPA_PARAM_AVAILABILITY_yes),
		0);
	spa_pod_builder_prop(b, SPA_PARAM_PROFILE_classes, 0);
	spa_pod_builder_push_struct(b, &f[1]);
	spa_pod_builder_int(b, n_classes);
	if (n_capture > 0) {
		spa_pod_builder_add_struct(b,
			SPA_POD_String("Audio/Source"),
			SPA_POD_Int(n_capture),
			SPA_POD_String("card.profile.devices"),
			SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Int, n_capture, capture));
	}
	if (n_playback > 0) {
		spa_pod_builder_add_struct(b,
			SPA_POD_String("Audio/Sink"),
			SPA_POD_Int(n_playback),
			SPA_POD_String("card.profile.devices"),
			SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Int, n_playback, playback));
	}
	spa_pod_builder_pop(b, &f[1]);
	if (current) {
		spa_pod_builder_prop(b, SPA_PARAM_PROFILE_save, 0);
		spa_pod_builder_bool(b, false);
	}
	return spa_pod_builder_pop(b, &f[0]);
}

/*
 * EnumRoute describes a route; Route describes the one that is active for
 * 'device'.  The Route deliberately carries no props: the session manager
 * then keeps reading volume and mute from the node itself.
 */
static struct spa_pod *build_route(struct card *card, struct spa_pod_builder *b,
		uint32_t id, uint32_t index, uint32_t device)
{
	struct route *r = &card->routes[index];
	struct spa_pod_frame f[2];
	uint32_t i;
	bool active = device != SPA_ID_INVALID;

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_ParamRoute, id);
	spa_pod_builder_add(b,
		SPA_PARAM_ROUTE_index, SPA_POD_Int(index),
		SPA_PARAM_ROUTE_direction, SPA_POD_Id(r->direction),
		SPA_PARAM_ROUTE_name, SPA_POD_String(r->name),
		SPA_PARAM_ROUTE_description, SPA_POD_String(r->description),
		SPA_PARAM_ROUTE_priority, SPA_POD_Int(r->priority),
		SPA_PARAM_ROUTE_available, SPA_POD_Id(r->available),
		0);
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_info, SPA_POD_PROP_FLAG_HINT_DICT);
	spa_pod_builder_push_struct(b, &f[1]);
	spa_pod_builder_int(b, (r->type[0] ? 1 : 0) + (active ? 2 : 0));
	if (r->type[0])
		spa_pod_builder_add(b, SPA_POD_String("port.type"),
				SPA_POD_String(r->type), NULL);
	if (active)
		spa_pod_builder_add(b,
				SPA_POD_String("route.hw-mute"), SPA_POD_String("false"),
				SPA_POD_String("route.hw-volume"), SPA_POD_String("false"),
				NULL);
	spa_pod_builder_pop(b, &f[1]);
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_profiles, 0);
	spa_pod_builder_push_array(b, &f[1]);
	spa_pod_builder_int(b, PROFILE_INDEX);
	spa_pod_builder_pop(b, &f[1]);
	if (active) {
		spa_pod_builder_prop(b, SPA_PARAM_ROUTE_device, 0);
		spa_pod_builder_int(b, device);
	}
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_devices, 0);
	spa_pod_builder_push_array(b, &f[1]);
	for (i = 0; i < r->n_devices; i++)
		spa_pod_builder_int(b, r->devices[i]);
	spa_pod_builder_pop(b, &f[1]);
	if (active) {
		spa_pod_builder_prop(b, SPA_PARAM_ROUTE_profile, 0);
		spa_pod_builder_int(b, PROFILE_INDEX);
		spa_pod_builder_prop(b, SPA_PARAM_ROUTE_save, 0);
		spa_pod_builder_bool(b, card->devs[device].save);
	}
	return spa_pod_builder_pop(b, &f[0]);
}

/* ------------------------------------------------------------------ */
/* routing                                                            */
/* ------------------------------------------------------------------ */

/*
 * Make 'index' the active route of 'device'.  The PAL node is redirected
 * first; the card state only follows when that worked, so a failure leaves
 * both on the previous route.
 */
static int device_set_route(struct card *card, uint32_t device, uint32_t index,
		bool save, const struct spa_pod *props)
{
	struct device *dev = &card->devs[device];
	struct route *r = &card->routes[index];
	bool changed = false;
	int res;

	if (dev->route != index) {
		if (r->available == SPA_PARAM_AVAILABILITY_no) {
			pw_log_warn("route '%s' is not available", r->name);
			return -ENODEV;
		}
		if (dev->binding && dev->binding->ops->set_devices) {
			res = dev->binding->ops->set_devices(dev->binding->data,
					r->pal, r->n_pal);
			if (res < 0) {
				pw_log_error("device %u: switching to route '%s' failed: %s",
						device, r->name, spa_strerror(res));
				return res;
			}
		}
		pw_log_info("device %u: route '%s' -> '%s'", device,
				dev->route == SPA_ID_INVALID ? "(none)" :
				card->routes[dev->route].name, r->name);
		dev->route = index;
		changed = true;
	}
	dev->save = save;

	/*
	 * pipewire-pulse sends volume and mute through the route when a card
	 * exists.  Only a user change (save) is passed on: the session manager
	 * also writes a default volume with save=false whenever it applies a
	 * route and that must not override the volume of a running stream.
	 */
	if (props && save && dev->binding && dev->binding->ops->set_props)
		dev->binding->ops->set_props(dev->binding->data, props);

	if (changed) {
		params_changed(card, false, true);
		emit_info(card, false);
	}
	return 0;
}

/*
 * A route that a user chose for one device is chosen for every other device
 * of the same direction that the route can serve: playing on the speaker
 * means every sink plays on the speaker, whichever node was addressed.  A
 * device the route cannot serve (the compress sink has no DisplayPort, for
 * instance) stays where it is.
 *
 * It is done when the request moves the device it addresses, or when it asks
 * for the choice to be kept (save = true: pactl, the desktop mixers).  A
 * request that leaves its device where it is must not move the others: the
 * session manager names a route for every device after a jack event, and a
 * device that cannot use the route it just chose for the others (the
 * compress sink after DisplayPort was plugged) would otherwise drag them
 * back to its own.  wpctl set-route sends no save, so it only synchronises
 * when the node it names changes.
 *
 * The devices are moved one by one and each one is handled on its own: a PAL
 * failure leaves that device on its previous route, which is logged, and the
 * others still follow.  Volume and mute belong to the node that was
 * addressed and are not copied.
 */
static void card_follow_route(struct card *card, uint32_t origin, uint32_t index,
		bool save)
{
	struct route *r = &card->routes[index];
	uint32_t d;

	if (!card->sync_routes)
		return;

	for (d = 0; d < MAX_DEVICES; d++) {
		struct device *dev = &card->devs[d];
		int res;

		if (d == origin || !dev->used || dev->direction != r->direction ||
		    !route_serves(r, d))
			continue;
		res = device_set_route(card, d, index, save, NULL);
		if (res < 0)
			pw_log_warn("device %u stays on route '%s' while device %u moved to '%s': %s",
					d, dev->route == SPA_ID_INVALID ? "(none)" :
					card->routes[dev->route].name,
					origin, r->name, spa_strerror(res));
	}
}

static void route_set_available(struct card *card, uint32_t index, uint32_t available)
{
	struct route *r = &card->routes[index];
	uint32_t d;

	if (r->available == available)
		return;

	pw_log_info("route '%s': availability %u -> %u", r->name, r->available, available);
	r->available = available;

	/* PAL has to know about an endpoint before a stream is moved to it */
	if (available != SPA_PARAM_AVAILABILITY_no)
		route_notify_pal(r, true);

	/*
	 * An unavailable route must not stay active: move its devices to the
	 * best remaining route.  A route that merely became available is only
	 * announced; whether to use it is the session manager's decision.
	 */
	if (available == SPA_PARAM_AVAILABILITY_no) {
		for (d = 0; d < MAX_DEVICES; d++) {
			uint32_t alt;

			if (!card->devs[d].used || card->devs[d].route != index)
				continue;
			alt = find_best_route(card, d, index);
			if (alt == SPA_ID_INVALID) {
				pw_log_warn("device %u: no route left to replace '%s'",
						d, r->name);
				continue;
			}
			/* a fallback is not a user choice, do not save it */
			device_set_route(card, d, alt, false, NULL);
		}
		route_notify_pal(r, false);
	}

	params_changed(card, true, true);
	emit_info(card, false);
}

/* ------------------------------------------------------------------ */
/* jacks                                                              */
/* ------------------------------------------------------------------ */

static uint32_t jack_bit(uint32_t code)
{
	switch (code) {
	case SW_HEADPHONE_INSERT:
		return JACK_HEADPHONE;
	case SW_LINEOUT_INSERT:
		return JACK_LINEOUT;
	case SW_MICROPHONE_INSERT:
		return JACK_MICROPHONE;
	default:
		return 0;
	}
}

static uint32_t jack_state_from_bitmap(const uint8_t *sw)
{
	uint32_t state = 0;

	if (SW_BIT(SW_HEADPHONE_INSERT, sw))
		state |= JACK_HEADPHONE;
	if (SW_BIT(SW_LINEOUT_INSERT, sw))
		state |= JACK_LINEOUT;
	if (SW_BIT(SW_MICROPHONE_INSERT, sw))
		state |= JACK_MICROPHONE;
	return state;
}

static uint32_t jack_route_availability(const struct jack *j, const struct route *r)
{
	return (j->state & r->jack_mask) ?
		SPA_PARAM_AVAILABILITY_yes : SPA_PARAM_AVAILABILITY_no;
}

static void jack_update_routes(struct jack *j)
{
	struct card *card = j->card;
	uint32_t i;

	for (i = 0; i < card->n_routes; i++) {
		struct route *r = &card->routes[i];

		if (r->jack == j)
			route_set_available(card, i, jack_route_availability(j, r));
	}
}

static void jack_close(struct jack *j)
{
	if (j->source) {
		pw_loop_destroy_source(pw_context_get_main_loop(j->card->context),
				j->source);
		j->source = NULL;
	}
	if (j->fd >= 0) {
		close(j->fd);
		j->fd = -1;
	}
}

static void on_jack_event(void *data, int fd, uint32_t mask)
{
	struct jack *j = data;
	struct input_event ev[16];
	ssize_t n;
	uint32_t old = j->state;
	int i;

	if (mask & (SPA_IO_ERR | SPA_IO_HUP)) {
		pw_log_error("jack '%s': error or hang-up on the input device", j->name);
		jack_close(j);
		/*
		 * Nothing reports the plug state any more.  Keeping the last state
		 * would keep routes available, and PAL told that their endpoint is
		 * connected, on the word of a device that is gone: take the jack as
		 * unplugged, so the nodes move to the best remaining route.
		 */
		j->state = 0;
		if (j->state != old) {
			pw_log_info("jack '%s': switches 0x%x -> 0x%x", j->name, old, j->state);
			jack_update_routes(j);
		}
		return;
	}

	while ((n = read(fd, ev, sizeof(ev))) > 0) {
		for (i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
			uint32_t bit;

			if (ev[i].type != EV_SW || (bit = jack_bit(ev[i].code)) == 0)
				continue;
			if (ev[i].value)
				j->state |= bit;
			else
				j->state &= ~bit;
		}
	}
	if (n < 0 && errno != EAGAIN && errno != EINTR)
		pw_log_error("jack '%s': read failed: %m", j->name);

	if (j->state != old) {
		pw_log_info("jack '%s': switches 0x%x -> 0x%x", j->name, old, j->state);
		jack_update_routes(j);
	}
}

int pw_pal_jack_open(const char *name)
{
	DIR *d;
	struct dirent *dir;
	int res = -ENOENT;

	d = opendir(DEV_INPUT_DIR);
	if (d == NULL) {
		res = -errno;
		pw_log_error("opendir(%s) failed: %m", DEV_INPUT_DIR);
		return res;
	}

	while ((dir = readdir(d)) != NULL) {
		char filepath[512], devname[256] = { 0, };
		uint8_t evbits[EV_MAX / 8 + 1] = { 0, };
		int fd;

		/* only the event character devices */
		if (dir->d_type != DT_CHR ||
		    strncmp(FILE_PREFIX, dir->d_name, strlen(FILE_PREFIX)) != 0)
			continue;

		snprintf(filepath, sizeof(filepath), "%s/%s", DEV_INPUT_DIR, dir->d_name);
		fd = open(filepath, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			pw_log_debug("open(%s) failed: %m", filepath);
			continue;
		}
		/*
		 * One byte is left out of the name's buffer: the kernel does not
		 * terminate a name that does not fit, and devname must stay a
		 * string for strstr().
		 */
		if (ioctl(fd, EVIOCGNAME(sizeof(devname) - 1), devname) < 0 ||
		    ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
			pw_log_debug("%s: cannot read the name or the event types: %m", filepath);
			close(fd);
			continue;
		}

		/*
		 * The name only has to contain the keyword, but a jack reports its
		 * plug state as switch events: a device that cannot report them is
		 * not the jack, and taking it would end the search for the right one.
		 */
		if (strstr(devname, name) != NULL && (evbits[EV_SW / 8] & (1 << (EV_SW % 8)))) {
			closedir(d);
			return fd;
		}
		close(fd);
	}
	closedir(d);
	pw_log_warn("no input device matching '%s' in %s", name, DEV_INPUT_DIR);
	return res;
}

/* Open the jack and read its present state; routes are updated by the caller. */
static int jack_start(struct jack *j)
{
	uint8_t sw[SW_BYTES];
	int res;

	j->fd = pw_pal_jack_open(j->name);
	if (j->fd < 0)
		return j->fd;

	memset(sw, 0, sizeof(sw));
	if (ioctl(j->fd, EVIOCGSW(sizeof(sw)), sw) < 0) {
		res = -errno;
		pw_log_error("jack '%s': cannot query the initial state: %m", j->name);
		goto error;
	}
	j->state = jack_state_from_bitmap(sw);

	if (fcntl(j->fd, F_SETFL, O_NONBLOCK) < 0) {
		res = -errno;
		goto error;
	}
	j->source = pw_loop_add_io(pw_context_get_main_loop(j->card->context), j->fd,
			SPA_IO_IN | SPA_IO_ERR | SPA_IO_HUP, false, on_jack_event, j);
	if (j->source == NULL) {
		res = -errno;
		pw_log_error("jack '%s': cannot watch the input device", j->name);
		goto error;
	}
	pw_log_info("jack '%s': watching, initial switches 0x%x", j->name, j->state);
	return 0;
error:
	close(j->fd);
	j->fd = -1;
	return res;
}

/* ------------------------------------------------------------------ */
/* spa_device                                                         */
/* ------------------------------------------------------------------ */

static int card_add_listener(void *object, struct spa_hook *listener,
		const struct spa_device_events *events, void *data)
{
	struct card *card = object;
	struct spa_hook_list save;

	spa_return_val_if_fail(card != NULL, -EINVAL);
	spa_return_val_if_fail(events != NULL, -EINVAL);

	spa_hook_list_isolate(&card->hooks, &save, listener, events, data);
	if (events->info)
		emit_info(card, true);
	spa_hook_list_join(&card->hooks, &save);
	return 0;
}

static int card_sync(void *object, int seq)
{
	struct card *card = object;

	spa_return_val_if_fail(card != NULL, -EINVAL);
	spa_device_emit_result(&card->hooks, seq, 0, 0, NULL);
	return 0;
}

static int card_enum_params(void *object, int seq, uint32_t id,
		uint32_t start, uint32_t num, const struct spa_pod *filter)
{
	struct card *card = object;
	struct spa_pod *param;
	struct spa_pod_builder b;
	struct spa_pod_builder_state state;
	struct spa_result_device_params result;
	uint8_t buffer[4096];
	uint32_t count = 0;

	spa_return_val_if_fail(card != NULL, -EINVAL);
	spa_return_val_if_fail(num != 0, -EINVAL);

	spa_pod_builder_init(&b, buffer, sizeof(buffer));
	spa_pod_builder_get_state(&b, &state);

	result.id = id;
	result.next = start;
next:
	result.index = result.next++;
	spa_pod_builder_reset(&b, &state);

	switch (id) {
	case SPA_PARAM_EnumProfile:
	case SPA_PARAM_Profile:
		if (result.index > 0)
			return 0;
		param = build_profile(card, &b, id, id == SPA_PARAM_Profile);
		break;
	case SPA_PARAM_EnumRoute:
		if (result.index >= card->n_routes)
			return 0;
		param = build_route(card, &b, id, result.index, SPA_ID_INVALID);
		break;
	case SPA_PARAM_Route:
		/* one entry per device that has an active route */
		while (true) {
			if (result.index >= MAX_DEVICES)
				return 0;
			if (card->devs[result.index].used &&
			    card->devs[result.index].route != SPA_ID_INVALID)
				break;
			result.index++;
		}
		result.next = result.index + 1;
		param = build_route(card, &b, id, card->devs[result.index].route,
				result.index);
		break;
	default:
		return -ENOENT;
	}
	if (param == NULL || b.state.offset > b.size)
		return -ENOSPC;

	if (spa_pod_filter(&b, &result.param, param, filter) < 0)
		goto next;

	spa_device_emit_result(&card->hooks, seq, 0,
			SPA_RESULT_TYPE_DEVICE_PARAMS, &result);

	if (++count != num)
		goto next;
	return 0;
}

static int card_set_param(void *object, uint32_t id, uint32_t flags,
		const struct spa_pod *param)
{
	struct card *card = object;
	int res;

	spa_return_val_if_fail(card != NULL, -EINVAL);

	switch (id) {
	case SPA_PARAM_Profile:
	{
		uint32_t idx = SPA_ID_INVALID;
		const char *name = NULL;
		bool save = false;

		/* there is a single profile, so there is nothing to switch */
		if (param == NULL)
			return 0;
		if ((res = spa_pod_parse_object(param,
				SPA_TYPE_OBJECT_ParamProfile, NULL,
				SPA_PARAM_PROFILE_index, SPA_POD_OPT_Int(&idx),
				SPA_PARAM_PROFILE_name, SPA_POD_OPT_String(&name),
				SPA_PARAM_PROFILE_save, SPA_POD_OPT_Bool(&save))) < 0)
			return res;
		if (idx == PROFILE_INDEX || (name && spa_streq(name, PROFILE_NAME)))
			return 0;
		return -EINVAL;
	}
	case SPA_PARAM_Route:
	{
		uint32_t idx = SPA_ID_INVALID, device;
		const char *name = NULL;
		struct spa_pod *props = NULL;
		bool save = false, moved;

		if (param == NULL)
			return -EINVAL;
		if ((res = spa_pod_parse_object(param,
				SPA_TYPE_OBJECT_ParamRoute, NULL,
				SPA_PARAM_ROUTE_index, SPA_POD_OPT_Int(&idx),
				SPA_PARAM_ROUTE_name, SPA_POD_OPT_String(&name),
				SPA_PARAM_ROUTE_device, SPA_POD_Int(&device),
				SPA_PARAM_ROUTE_props, SPA_POD_OPT_Pod(&props),
				SPA_PARAM_ROUTE_save, SPA_POD_OPT_Bool(&save))) < 0) {
			pw_log_warn("can't parse route");
			return res;
		}
		if (device >= MAX_DEVICES || !card->devs[device].used)
			return -EINVAL;
		if (idx == SPA_ID_INVALID && name == NULL)
			return -EINVAL;
		if (idx == SPA_ID_INVALID)
			idx = find_route_by_name(card, name);
		if (idx >= card->n_routes)
			return -EINVAL;
		if (!route_serves(&card->routes[idx], device) ||
		    card->routes[idx].direction != card->devs[device].direction)
			return -EINVAL;
		moved = card->devs[device].route != idx;
		if ((res = device_set_route(card, device, idx, save, props)) < 0)
			return res;
		if (moved || save)
			card_follow_route(card, device, idx, save);
		return 0;
	}
	default:
		return -ENOENT;
	}
}

static const struct spa_device_methods card_methods = {
	SPA_VERSION_DEVICE_METHODS,
	.add_listener = card_add_listener,
	.sync = card_sync,
	.enum_params = card_enum_params,
	.set_param = card_set_param,
};

/* ------------------------------------------------------------------ */
/* lifecycle                                                          */
/* ------------------------------------------------------------------ */

/*
 * pw_context_destroy() destroys the devices of a context before its modules,
 * so by the time card_destroy() runs the device may be gone already.
 */
static void card_device_destroy(void *data)
{
	struct card *card = data;

	spa_hook_remove(&card->device_listener);
	card->device = NULL;
}

static const struct pw_impl_device_events card_device_events = {
	PW_VERSION_IMPL_DEVICE_EVENTS,
	.destroy = card_device_destroy,
};

static void card_destroy(void *data)
{
	struct card *card = data;
	struct jack *j;
	uint32_t i;

	spa_hook_remove(&card->module_listener);
	spa_list_remove(&card->link);

	/* nodes may outlive the card: let them know it is gone */
	for (i = 0; i < MAX_DEVICES; i++) {
		if (card->devs[i].binding) {
			card->devs[i].binding->card = NULL;
			card->devs[i].binding = NULL;
		}
	}
	spa_list_consume(j, &card->jacks, link) {
		spa_list_remove(&j->link);
		jack_close(j);
		free(j);
	}
	for (i = 0; i < card->n_routes; i++)
		route_notify_pal(&card->routes[i], false);

	if (card->device)
		pw_impl_device_destroy(card->device);
	pw_properties_free(card->props);
	free(card);

	/* the pal_init() reference of the module that created the card */
	pw_pal_wait_for_closers();
	pal_deinit();
}

static const struct pw_impl_module_events card_module_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = card_destroy,
};

static struct card *card_find(const char *name)
{
	struct card *card;

	spa_list_for_each(card, &cards, link)
		if (spa_streq(pw_properties_get(card->props, PW_KEY_DEVICE_NAME), name))
			return card;
	return NULL;
}

int pw_pal_card_module_init(struct pw_impl_module *module,
		const struct pw_properties *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	struct card *card;
	struct jack *j;
	const char *name, *str;
	uint32_t i;
	int res;

	PW_LOG_TOPIC_INIT(card_log_topic);

	name = pw_properties_get(args, "card.name");
	str = pw_properties_get(args, "card.routes");
	if (name == NULL || str == NULL) {
		pw_log_error("a card needs card.name and card.routes");
		return -EINVAL;
	}
	if (card_find(name) != NULL) {
		pw_log_error("card '%s' exists already", name);
		return -EEXIST;
	}

	card = calloc(1, sizeof(*card));
	if (card == NULL)
		return -errno;
	card->context = context;
	card->module = module;
	card->sync_routes = pw_properties_get_bool(args, "card.route-sync", true);
	spa_list_init(&card->jacks);
	spa_hook_list_init(&card->hooks);
	for (i = 0; i < MAX_DEVICES; i++)
		card->devs[i].route = SPA_ID_INVALID;

	card->props = pw_properties_new(
			PW_KEY_DEVICE_NAME, name,
			PW_KEY_DEVICE_API, "pal",
			PW_KEY_MEDIA_CLASS, "Audio/Device",
			PW_KEY_DEVICE_ICON_NAME, "audio-card",
			NULL);
	if (card->props == NULL) {
		res = -errno;
		goto error;
	}
	pw_properties_setf(card->props, PW_KEY_OBJECT_PATH, "pal:%s", name);
	pw_properties_set(card->props, PW_KEY_DEVICE_DESCRIPTION,
			pw_properties_get(args, "card.description") ?
			pw_properties_get(args, "card.description") : "AudioReach PAL");
	pw_properties_set(card->props, PW_KEY_DEVICE_NICK, name);

	/* which PAL devices this target has, chosen by the ALSA sound card name */
	if ((res = pw_pal_target_load(context, pw_properties_get(args, "card.sound-card"),
					&card->target)) < 0) {
		pw_log_error("can't load the supported devices of the target: %s",
				spa_strerror(res));
		goto error;
	}

	{
		struct spa_json it[2];
		const char *val;
		int len;

		spa_json_init(&it[0], str, strlen(str));
		if (spa_json_enter_array(&it[0], &it[1]) <= 0) {
			pw_log_error("card.routes must be an array");
			res = -EINVAL;
			goto error;
		}
		while ((len = spa_json_next(&it[1], &val)) > 0) {
			if (spa_json_is_container(val, len))
				len = spa_json_container_len(&it[1], val, len);
			if ((res = parse_route(card, val, len)) < 0)
				goto error;
		}
		if (len < 0) {
			pw_log_error("card.routes is malformed");
			res = -EINVAL;
			goto error;
		}
		if (card->n_routes == 0) {
			if (!card->target.filter) {
				pw_log_error("card.routes is empty");
				res = -EINVAL;
				goto error;
			}
			/*
			 * Nothing wrong with the configuration: this target has none
			 * of the devices.  The card stays, empty, so the nodes bound
			 * to it find that out and are not created.  Failing here
			 * would stop PipeWire, because the module is not optional.
			 */
			pw_log_warn("card '%s': sound card '%s' supports none of the routes",
					name, card->target.sound_card);
		}
	}

	/* Read the jacks now so the initial availability is right. */
	spa_list_for_each(j, &card->jacks, link) {
		if (jack_start(j) < 0) {
			/*
			 * No input device reports this jack, so its state is
			 * unknown.  A route that only uses the jack to see the
			 * plug is then taken as always there: a board can have the
			 * connector and no detection for it, and the route would
			 * stay unavailable forever.  A route that tells PAL about
			 * the connection needs the plug event, so it stays
			 * unavailable.
			 */
			pw_log_warn("jack '%s' not found: no plug detection for it", j->name);
			for (i = 0; i < card->n_routes; i++) {
				struct route *r = &card->routes[i];

				if (r->jack != j)
					continue;
				if (r->pal_connection) {
					pw_log_warn("route '%s' stays unavailable: PAL needs its connection event",
							r->name);
					continue;
				}
				pw_log_info("route '%s' is always available: jack '%s' is not found",
						r->name, j->name);
				r->available = SPA_PARAM_AVAILABILITY_yes;
			}
			continue;
		}
		for (i = 0; i < card->n_routes; i++) {
			struct route *r = &card->routes[i];

			if (r->jack != j)
				continue;
			r->available = jack_route_availability(j, r);
			if (r->available == SPA_PARAM_AVAILABILITY_yes)
				route_notify_pal(r, true);
		}
	}

	/*
	 * A route without a jack is always there and nothing will ever report
	 * it later, so PAL has to hear about it now.  Only a route with
	 * pal.connection does anything here.
	 */
	for (i = 0; i < card->n_routes; i++) {
		struct route *r = &card->routes[i];

		if (r->jack == NULL && r->available == SPA_PARAM_AVAILABILITY_yes)
			route_notify_pal(r, true);
	}

	/* the route each device starts with, until the session manager decides */
	for (i = 0; i < MAX_DEVICES; i++) {
		uint32_t k, best;

		if (!card->devs[i].used)
			continue;
		best = find_best_route(card, i, SPA_ID_INVALID);
		for (k = 0; best == SPA_ID_INVALID && k < card->n_routes; k++)
			if (route_serves(&card->routes[k], i))
				best = k;
		card->devs[i].route = best;
		pw_log_info("device %u starts on route '%s'", i, card->routes[best].name);
	}

	card->params[IDX_EnumProfile] = SPA_PARAM_INFO(SPA_PARAM_EnumProfile, SPA_PARAM_INFO_READ);
	card->params[IDX_Profile] = SPA_PARAM_INFO(SPA_PARAM_Profile, SPA_PARAM_INFO_READWRITE);
	card->params[IDX_EnumRoute] = SPA_PARAM_INFO(SPA_PARAM_EnumRoute, SPA_PARAM_INFO_READ);
	card->params[IDX_Route] = SPA_PARAM_INFO(SPA_PARAM_Route, SPA_PARAM_INFO_READWRITE);
	card->info = SPA_DEVICE_INFO_INIT();
	card->info_all = SPA_DEVICE_CHANGE_MASK_FLAGS |
			SPA_DEVICE_CHANGE_MASK_PROPS |
			SPA_DEVICE_CHANGE_MASK_PARAMS;
	card->info.flags = 0;
	card->info.params = card->params;
	card->info.n_params = N_PARAMS;

	card->spa.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Device,
			SPA_VERSION_DEVICE, &card_methods, card);

	card->device = pw_context_create_device(context,
			pw_properties_copy(card->props), 0);
	if (card->device == NULL) {
		res = -errno;
		pw_log_error("can't create the device: %m");
		goto error;
	}
	pw_impl_device_set_implementation(card->device, &card->spa);
	if ((res = pw_impl_device_register(card->device, NULL)) < 0) {
		pw_log_error("can't register the device: %s", spa_strerror(res));
		pw_impl_device_destroy(card->device);
		card->device = NULL;
		goto error;
	}
	pw_impl_device_add_listener(card->device, &card->device_listener,
			&card_device_events, card);

	spa_list_append(&cards, &card->link);
	pw_impl_module_add_listener(module, &card->module_listener,
			&card_module_events, card);
	pw_log_info("card '%s' registered with %u routes (device id %u)", name,
			card->n_routes,
			pw_global_get_id(pw_impl_device_get_global(card->device)));
	return 0;

error:
	{
		struct jack *tmp;
		uint32_t k;

		spa_list_consume(tmp, &card->jacks, link) {
			spa_list_remove(&tmp->link);
			jack_close(tmp);
			free(tmp);
		}
		/*
		 * The routes that PAL was told are connected go back, as
		 * card_destroy() does: this card is not going to exist.  A route
		 * that was never announced is skipped by route_notify_pal().
		 */
		for (k = 0; k < card->n_routes; k++)
			route_notify_pal(&card->routes[k], false);
	}
	pw_properties_free(card->props);
	free(card);
	return res;
}

struct pw_pal_card_binding *pw_pal_card_bind_node(const char *name,
		uint32_t device, bool playback,
		const struct pw_pal_card_node_ops *ops, void *data,
		pal_device_id_t *ids, uint32_t *n_ids, uint32_t *device_id)
{
	struct card *card;
	struct device *dev;
	struct route *r;
	struct pw_pal_card_binding *b;

	PW_LOG_TOPIC_INIT(card_log_topic);

	card = card_find(name);
	if (card == NULL) {
		pw_log_error("card '%s' not found, load its module before the nodes", name);
		errno = ENOENT;
		return NULL;
	}
	if (device >= MAX_DEVICES) {
		pw_log_error("card '%s' has no device %u", name, device);
		errno = EINVAL;
		return NULL;
	}
	if (!card->devs[device].used) {
		if (card->devs[device].declared) {
			/* its routes were left out: this target does not have the device */
			errno = ENODEV;
		} else {
			pw_log_error("card '%s' has no routes for device %u", name, device);
			errno = EINVAL;
		}
		return NULL;
	}
	dev = &card->devs[device];
	if (dev->direction != (playback ? SPA_DIRECTION_OUTPUT : SPA_DIRECTION_INPUT)) {
		pw_log_error("card '%s': device %u is a %s device", name, device,
				playback ? "capture" : "playback");
		errno = EINVAL;
		return NULL;
	}
	if (dev->binding != NULL) {
		pw_log_error("card '%s': device %u is bound to a node already", name, device);
		errno = EBUSY;
		return NULL;
	}
	b = calloc(1, sizeof(*b));
	if (b == NULL)
		return NULL;
	b->card = card;
	b->device = device;
	b->ops = ops;
	b->data = data;
	dev->binding = b;
	spa_list_append(&bindings, &b->link);

	r = &card->routes[dev->route];
	memcpy(ids, r->pal, r->n_pal * sizeof(ids[0]));
	*n_ids = r->n_pal;
	*device_id = pw_global_get_id(pw_impl_device_get_global(card->device));
	return b;
}

void pw_pal_card_unbind_node(struct pw_pal_card_binding *b)
{
	if (b == NULL)
		return;
	if (b->card && b->card->devs[b->device].binding == b)
		b->card->devs[b->device].binding = NULL;
	spa_list_remove(&b->link);
	free(b);
}

struct reset_msg {
	struct pw_pal_card_binding *binding;	/* only compared, never used from the sender */
	uint32_t n_ids;
	pal_device_id_t ids[PW_PAL_CARD_MAX_PAL_DEVICES];
};

static int do_devices_reset(struct spa_loop *loop, bool async, uint32_t seq,
		const void *data, size_t size, void *user_data)
{
	const struct reset_msg *m = data;
	struct pw_pal_card_binding *b;
	struct card *card;
	struct device *dev;
	uint32_t i;

	/* the node may have been destroyed after the message was queued */
	spa_list_for_each(b, &bindings, link)
		if (b == m->binding)
			break;
	if (&b->link == &bindings || b->card == NULL)
		return 0;

	card = b->card;
	dev = &card->devs[b->device];
	for (i = 0; i < card->n_routes; i++) {
		struct route *r = &card->routes[i];

		if (!route_serves(r, b->device) || r->n_pal != m->n_ids ||
		    memcmp(r->pal, m->ids, m->n_ids * sizeof(m->ids[0])) != 0)
			continue;
		if (dev->route != i) {
			pw_log_warn("device %u: stream stayed on route '%s', not '%s'",
					b->device, r->name,
					dev->route == SPA_ID_INVALID ? "(none)" :
					card->routes[dev->route].name);
			dev->route = i;
			dev->save = false;
			params_changed(card, false, true);
			emit_info(card, false);
		}
		return 0;
	}
	pw_log_warn("device %u: no route matches the PAL devices the stream is on",
			b->device);
	return 0;
}

void pw_pal_card_node_devices_reset(struct pw_loop *main_loop,
		struct pw_pal_card_binding *binding,
		const pal_device_id_t *ids, uint32_t n_ids)
{
	struct reset_msg m;

	if (binding == NULL || main_loop == NULL || n_ids > SPA_N_ELEMENTS(m.ids))
		return;
	spa_zero(m);
	m.binding = binding;
	m.n_ids = n_ids;
	memcpy(m.ids, ids, n_ids * sizeof(ids[0]));
	pw_loop_invoke(main_loop, do_devices_reset, SPA_ID_INVALID, &m, sizeof(m),
			false, NULL);
}
