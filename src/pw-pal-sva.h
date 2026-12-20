/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef PW_PAL_SVA_H
#define PW_PAL_SVA_H

#include <stdint.h>
#include <stdbool.h>
#include <pipewire/stream.h>

struct pw_userdata;
struct pw_impl_node;

int  pw_pal_sva_init(struct pw_userdata *udata);
void pw_pal_sva_destroy(struct pw_userdata *udata);
int  pw_pal_sva_process(struct pw_userdata *udata, void *dest_buffer,
                         uint32_t max_size, uint32_t *out_size);
bool pw_pal_sva_delivery_pending(struct pw_userdata *udata);
void pw_pal_sva_stream_drained(struct pw_userdata *udata);
void pw_pal_sva_stream_state_changed(struct pw_userdata *udata,
                                      enum pw_stream_state old, enum pw_stream_state state);
void pw_pal_sva_consumer_linked(struct pw_userdata *udata, struct pw_impl_node *peer_node);
void pw_pal_sva_consumer_unlinked(struct pw_userdata *udata, struct pw_impl_node *peer_node);
int  pw_pal_sva_set_param(struct pw_userdata *udata, const char *key, const char *val);

#endif /* PW_PAL_SVA_H */
