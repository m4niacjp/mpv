// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <stdbool.h>
#include <windows.h>
#include <d3d11.h>

struct mp_async_queue;
struct mp_filter;
struct mp_image;
struct mp_log;
struct vpp_bridge;

struct mp_filter *vpp_async_create(struct mp_filter *parent, void *opts,
    struct mp_filter *(*create)(struct mp_filter *, void *, struct mp_async_queue *));
struct vpp_bridge *vpp_bridge_create(ID3D11Device *vo, struct mp_log *log);
bool vpp_bridge_supports_refs(UINT past, UINT future);
ID3D11Device *vpp_bridge_device(struct vpp_bridge *b);
void vpp_bridge_flush(struct vpp_bridge *b);
void vpp_bridge_reset(struct vpp_bridge *b);
ID3D11Texture2D *vpp_bridge_input(struct vpp_bridge *b, struct mp_image *img);
ID3D11Texture2D *vpp_bridge_output(struct vpp_bridge *b, ID3D11Texture2D *dst);
bool vpp_bridge_finish(struct vpp_bridge *b, ID3D11Texture2D *dst);
