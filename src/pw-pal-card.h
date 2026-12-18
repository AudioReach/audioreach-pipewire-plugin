/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PW_PAL_CARD_H
#define PW_PAL_CARD_H

#include <stdbool.h>
#include <stdint.h>

#include <spa/pod/pod.h>
#include <pipewire/impl.h>
#include <PalDefs.h>

/*
 * A PAL "card" is an in-process SPA device that exposes the PAL endpoints as PipeWire
 * Profile/Route parameters; the PAL nodes bind to it through card.profile.device.  Jack
 * detection only changes a route's availability; WirePlumber or a client chooses the route.
 */

/* Upper bound on PAL devices in one route (matches MAX_DEVICES in the plugin) */
#define PW_PAL_CARD_MAX_PAL_DEVICES	4

struct pw_pal_card_binding;

/* Implemented by the PAL node and invoked by the card on the main loop. */
struct pw_pal_card_node_ops {
	/* Make the node use the given PAL devices.  Idempotent; keeps the PAL stream type; on
	 * failure leaves the node on its previous devices. */
	int (*set_devices)(void *data, const pal_device_id_t *ids, uint32_t n_ids);
	/* Apply a Props object (volume, mute) that arrived through a Route. */
	int (*set_props)(void *data, const struct spa_pod *props);
};

/*
 * Create the card described by the module arguments (card.name, card.routes); it is
 * destroyed with the module.  The caller has called pal_init(): on 0 the card owns that
 * reference and calls pal_deinit() on destroy, on an error it is still the caller's.
 */
int pw_pal_card_module_init(struct pw_impl_module *module,
			    const struct pw_properties *props);

/*
 * Bind a PAL node to logical device 'device' of the card 'name'.  On success the PAL
 * devices of the device's active route are returned in ids/n_ids and *device_id is the
 * card's global id, to be published as device.id on the node.
 */
struct pw_pal_card_binding *pw_pal_card_bind_node(const char *name,
		uint32_t device, bool playback,
		const struct pw_pal_card_node_ops *ops, void *data,
		pal_device_id_t *ids, uint32_t *n_ids, uint32_t *device_id);

void pw_pal_card_unbind_node(struct pw_pal_card_binding *binding);

/* pw-pal-plugin.c: wait for PAL streams that are closing in the background, before pal_deinit() */
void pw_pal_wait_for_closers(void);

/*
 * The node runs on other PAL devices than the card asked for because a deferred switch
 * failed.  Any thread: the card moves its route state back to the route that matches ids,
 * on the main loop.
 */
void pw_pal_card_node_devices_reset(struct pw_loop *main_loop,
		struct pw_pal_card_binding *binding,
		const pal_device_id_t *ids, uint32_t n_ids);

/* Open the evdev input device whose name contains 'name'; an O_RDONLY descriptor or a
 * negative errno.  Shared with the per-node jack handling in pw-pal-plugin.c. */
int pw_pal_jack_open(const char *name);

/* Convert a PAL device name such as OUT_SPEAKER, or a number, to its id. */
int pw_pal_device_from_string(const char *str, int len, pal_device_id_t *id);

#endif /* PW_PAL_CARD_H */
