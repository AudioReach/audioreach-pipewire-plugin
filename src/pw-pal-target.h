/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PW_PAL_TARGET_H
#define PW_PAL_TARGET_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include <pipewire/impl.h>
#include <PalDefs.h>

/*
 * Which PAL devices a target supports.
 *
 * PAL names its per-target files after the ALSA sound card: a card called
 * "<target>-<form factor>-<variant>-snd-card" selects
 * resourcemanager_<target>_<form factor>_<variant>.xml, and falls back to
 * resourcemanager_<target>_<form factor>.xml.  The same two keys are used here
 * to pick an entry from the "pal.targets" section of the PipeWire
 * configuration (configs/pw-pal-targets.conf).
 *
 * The card publishes only the routes whose PAL devices are all listed in
 * the entry.
 */

/* Same limit as PAL's XML_PATH_EXTN_MAX_SIZE */
#define PW_PAL_TARGET_KEY_MAX		80
#define PW_PAL_TARGET_NAME_MAX		128
#define PW_PAL_TARGET_MAX_DEVICES	32

struct pw_pal_target {
	/* sound card name as ALSA reports it, empty if it could not be read */
	char sound_card[PW_PAL_TARGET_NAME_MAX];
	/* the target key of the entry that was used, empty if none */
	char key[PW_PAL_TARGET_KEY_MAX];

	/* false: no list applies and every route is accepted */
	bool filter;
	pal_device_id_t devices[PW_PAL_TARGET_MAX_DEVICES];
	uint32_t n_devices;
};

/*
 * PAL's way of turning a sound card name into file name parts
 * (ResourceManager::getFileNameExtn): "qcm6490-rb3-vision-snd-card" gives
 * key "qcm6490_rb3_vision" and key_wo_variant "qcm6490_rb3".  key_wo_variant
 * is empty when the name has no variant.  Both buffers hold 'size' bytes.
 */
void pw_pal_target_keys(const char *sound_card, char *key, char *key_wo_variant,
		size_t size);

/*
 * Read the name of the sound card PAL uses, the first card in
 * <asound_dir>/cards that is not a USB card.  A NULL asound_dir means
 * /proc/asound.  Returns 0, or a negative errno.
 */
int pw_pal_target_read_sound_card(const char *asound_dir, char *name, size_t size);

/*
 * Choose the entry for the sound card from the "pal.targets" sections of the
 * configuration.  'sound_card' is used as it is when it is not NULL (to
 * override ALSA), otherwise the name is read from /proc/asound.
 *
 * Returns 0 and leaves t->filter false when nothing restricts the card: no
 * "pal.targets" section, or no entry for this sound card.  Returns a negative
 * errno when the entry that matches is malformed.
 */
int pw_pal_target_load(struct pw_context *context, const char *sound_card,
		struct pw_pal_target *t);

/*
 * Look for the entry whose target list names 'key' in the text of one
 * "pal.targets" section (an array of objects).  Returns 1 and fills 't' when
 * there is one, 0 when there is none, a negative errno when the section or
 * the entry that names the key is malformed.
 */
int pw_pal_target_select(const char *section, size_t len, const char *key,
		struct pw_pal_target *t);

bool pw_pal_target_supports(const struct pw_pal_target *t, pal_device_id_t id);

#endif /* PW_PAL_TARGET_H */
