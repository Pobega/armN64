/* Copyright (c) 2026 Pobega
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#pragma once

#include <stdbool.h>

// Pictures for a GL/GLES frontend, drawn by the core's own Vulkan context (vkgl): each finished
// picture is exported through a dma-buf (EGL_EXT_image_dma_buf_import) and blitted straight into
// the frontend's framebuffer, falling back to a CPU readback and texture upload when dma-buf isn't
// available.

// The frontend's GL/GLES context, made (again): true when pictures can be presented to it.
bool glPresentReset(void* (*getProc)(const char* name));
// The frontend's GL/GLES context is going: release imported EGL images, textures and framebuffers.
void glPresentDestroy(void);
// Presents the picture currently in vkgl's frontend framebuffer (vkFbo) into targetFramebuffer
// (in the current GL/GLES context), flipping vertically when flip is true.
bool glPresentShow(unsigned vkFbo, unsigned targetFramebuffer, int width, int height, bool flip);
// Whether pictures share GPU memory via dma-buf (else each frame is read back and uploaded).
bool glPresentShared(void);
