/* Copyright (c) 2026 Pobega
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "glpresent.h"

#ifndef ARMN64_VULKAN

bool glPresentReset(void* (*getProc)(const char* name)) {
	(void) getProc;
	return false;
}
void glPresentDestroy(void) {
}
bool glPresentShow(unsigned vkFbo, unsigned targetFramebuffer, int width, int height, bool flip) {
	(void) vkFbo;
	(void) targetFramebuffer;
	(void) width;
	(void) height;
	(void) flip;
	return false;
}
bool glPresentShared(void) {
	return false;
}

#else

#include "vkgl.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void* EGLDisplay;
typedef void* EGLImage;
typedef int32_t EGLint;

enum {
	GL_TEXTURE_2D = 0x0DE1, GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9,
	GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_COLOR_BUFFER_BIT = 0x4000, GL_NEAREST = 0x2600,
	GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800, GL_SCISSOR_TEST = 0x0C11,
	GL_RGBA = 0x1908, GL_RGBA8 = 0x8058, GL_UNSIGNED_BYTE = 0x1401, GL_UNPACK_ALIGNMENT = 0x0CF5, GL_UNPACK_ROW_LENGTH = 0x0CF2,
	GL_PIXEL_UNPACK_BUFFER = 0x88EC, GL_TEXTURE_BINDING_2D = 0x8069, GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6,
	GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
	EGL_NONE = 0x3038, EGL_EXTENSIONS = 0x3055, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056, EGL_LINUX_DMA_BUF_EXT = 0x3270,
	EGL_LINUX_DRM_FOURCC_EXT = 0x3271, EGL_DMA_BUF_PLANE0_FD_EXT = 0x3272, EGL_DMA_BUF_PLANE0_OFFSET_EXT = 0x3273,
	EGL_DMA_BUF_PLANE0_PITCH_EXT = 0x3274, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT = 0x3443, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT = 0x3444,
	// R8G8B8A8 in memory, matching VK_FORMAT_R8G8B8A8_UNORM and GL_RGBA8.
	DRM_FORMAT_ABGR8888 = 0x34324241,
};

static struct {
	void (*GenTextures)(int, unsigned*);
	void (*DeleteTextures)(int, const unsigned*);
	void (*BindTexture)(unsigned, unsigned);
	void (*TexParameteri)(unsigned, unsigned, int);
	void (*TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
	void (*TexSubImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
	void (*GenFramebuffers)(int, unsigned*);
	void (*DeleteFramebuffers)(int, const unsigned*);
	void (*BindFramebuffer)(unsigned, unsigned);
	void (*FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
	unsigned (*CheckFramebufferStatus)(unsigned);
	void (*BlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned);
	void (*Disable)(unsigned);
	void (*PixelStorei)(unsigned, int);
	void (*BindBuffer)(unsigned, unsigned);
	void (*GetIntegerv)(unsigned, int*);
} gl;

static const char* const glNames[] = {
	"glGenTextures", "glDeleteTextures", "glBindTexture", "glTexParameteri", "glTexImage2D", "glTexSubImage2D",
	"glGenFramebuffers", "glDeleteFramebuffers", "glBindFramebuffer", "glFramebufferTexture2D",
	"glCheckFramebufferStatus", "glBlitFramebuffer", "glDisable", "glPixelStorei", "glBindBuffer", "glGetIntegerv",
};

static struct {
	EGLDisplay (*GetCurrentDisplay)(void);
	const char* (*QueryString)(EGLDisplay, EGLint);
	EGLImage (*CreateImageKHR)(EGLDisplay, void*, unsigned, void*, const EGLint*);
	unsigned (*DestroyImageKHR)(EGLDisplay, EGLImage);
	void (*EGLImageTargetTexture2DOES)(unsigned, void*);
} egl;

static void (*vkBindFramebuffer)(unsigned, unsigned);
static void (*vkReadPixels)(int, int, int, int, unsigned, unsigned, void*);

enum { SLOTS = 4 };
static struct Slot {
	EGLImage eglImage;
	unsigned texture, framebuffer;
	uint64_t serial;
} slots[SLOTS];

static void* eglLib;
static EGLDisplay display;
static bool ready, sharing, modifiers;

static unsigned fallbackTex, fallbackFbo;
static int fallbackWidth, fallbackHeight;
static uint8_t* fallbackPixels;
static size_t fallbackBytes;

static bool hasExtension(const char* list, const char* name) {
	size_t const n = strlen(name);
	for (const char* p = list; p && (p = strstr(p, name)) != NULL; p += n) {
		if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) {
			return true;
		}
	}
	return false;
}

static void* findEglProc(void* (*getProc)(const char*), void* (*eglGetProc)(const char*), const char* name) {
	void* p = getProc ? getProc(name) : NULL;
	if (!p && eglLib) {
		p = dlsym(eglLib, name);
	}
	if (!p && eglGetProc) {
		p = eglGetProc(name);
	}
	return p;
}

static void freeSlot(struct Slot* s) {
	if (s->framebuffer) {
		gl.DeleteFramebuffers(1, &s->framebuffer);
	}
	if (s->texture) {
		gl.DeleteTextures(1, &s->texture);
	}
	if (s->eglImage && display && egl.DestroyImageKHR) {
		egl.DestroyImageKHR(display, s->eglImage);
	}
	memset(s, 0, sizeof(*s));
}

static bool importSlot(struct Slot* s, const struct VkglSharedImage* shared) {
	freeSlot(s);
	if (shared->fd < 0 || !shared->width || !shared->height) {
		return false;
	}
	EGLint attrs[] = {
		EGL_WIDTH, (EGLint) shared->width,
		EGL_HEIGHT, (EGLint) shared->height,
		EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ABGR8888,
		EGL_DMA_BUF_PLANE0_FD_EXT, shared->fd,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint) shared->offset,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint) shared->pitch,
		EGL_NONE,
		0, 0, 0, 0,
	};
	// Try without explicit modifiers first (required by some EGL 1.4 drivers like PowerVR);
	// if that fails and the modifier extension is present, retry with DRM_FORMAT_MOD_LINEAR (0).
	s->eglImage = egl.CreateImageKHR(display, NULL, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	if (!s->eglImage && modifiers) {
		attrs[12] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
		attrs[13] = 0;
		attrs[14] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
		attrs[15] = 0;
		attrs[16] = EGL_NONE;
		s->eglImage = egl.CreateImageKHR(display, NULL, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	}
	if (!s->eglImage) {
		return false;
	}
	int prevTex = 0, prevDraw = 0, prevRead = 0;
	gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
	gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
	gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);

	gl.GenTextures(1, &s->texture);
	gl.BindTexture(GL_TEXTURE_2D, s->texture);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	egl.EGLImageTargetTexture2DOES(GL_TEXTURE_2D, s->eglImage);

	gl.GenFramebuffers(1, &s->framebuffer);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, s->framebuffer);
	gl.FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->texture, 0);
	bool const ok = gl.CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

	gl.BindTexture(GL_TEXTURE_2D, (unsigned) prevTex);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, (unsigned) prevDraw);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned) prevRead);
	if (!ok) {
		freeSlot(s);
		return false;
	}
	s->serial = shared->serial;
	return true;
}

bool glPresentReset(void* (*getProc)(const char* name)) {
	glPresentDestroy();
	void** fns = (void**) &gl;
	for (size_t i = 0; i < sizeof(glNames) / sizeof(*glNames); ++i) {
		fns[i] = getProc(glNames[i]);
		if (!fns[i]) {
			return false;
		}
	}
	vkBindFramebuffer = (void (*)(unsigned, unsigned)) vkglProc("glBindFramebuffer");
	vkReadPixels = (void (*)(int, int, int, int, unsigned, unsigned, void*)) vkglProc("glReadPixels");
	if (!vkBindFramebuffer || !vkReadPixels) {
		return false;
	}

	eglLib = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
	if (!eglLib) {
		eglLib = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
	}
	void* (*eglGetProc)(const char*) = eglLib ? (void* (*)(const char*)) dlsym(eglLib, "eglGetProcAddress") : NULL;
	egl.GetCurrentDisplay = (EGLDisplay (*)(void)) findEglProc(getProc, eglGetProc, "eglGetCurrentDisplay");
	egl.QueryString = (const char* (*)(EGLDisplay, EGLint)) findEglProc(getProc, eglGetProc, "eglQueryString");
	egl.CreateImageKHR = (EGLImage (*)(EGLDisplay, void*, unsigned, void*, const EGLint*)) findEglProc(getProc, eglGetProc, "eglCreateImageKHR");
	egl.DestroyImageKHR = (unsigned (*)(EGLDisplay, EGLImage)) findEglProc(getProc, eglGetProc, "eglDestroyImageKHR");
	egl.EGLImageTargetTexture2DOES = (void (*)(unsigned, void*)) findEglProc(getProc, eglGetProc, "glEGLImageTargetTexture2DOES");

	display = egl.GetCurrentDisplay ? egl.GetCurrentDisplay() : NULL;
	const char* exts = display && egl.QueryString ? egl.QueryString(display, EGL_EXTENSIONS) : NULL;
	sharing = display && hasExtension(exts, "EGL_EXT_image_dma_buf_import") &&
	          egl.CreateImageKHR && egl.DestroyImageKHR && egl.EGLImageTargetTexture2DOES;
	modifiers = sharing && hasExtension(exts, "EGL_EXT_image_dma_buf_import_modifiers");
	ready = true;
	return true;
}

void glPresentDestroy(void) {
	if (ready) {
		for (int i = 0; i < SLOTS; ++i) {
			freeSlot(&slots[i]);
		}
		if (fallbackFbo) {
			gl.DeleteFramebuffers(1, &fallbackFbo);
			fallbackFbo = 0;
		}
		if (fallbackTex) {
			gl.DeleteTextures(1, &fallbackTex);
			fallbackTex = 0;
		}
	}
	free(fallbackPixels);
	fallbackPixels = NULL;
	fallbackBytes = 0;
	fallbackWidth = fallbackHeight = 0;
	if (eglLib) {
		dlclose(eglLib);
		eglLib = NULL;
	}
	display = NULL;
	ready = sharing = modifiers = false;
	memset(&gl, 0, sizeof(gl));
	memset(&egl, 0, sizeof(egl));
}

bool glPresentShared(void) {
	return sharing;
}

static bool showFallback(unsigned vkFbo, unsigned targetFramebuffer, int width, int height, bool flip) {
	size_t const need = (size_t) width * (size_t) height * 4;
	if (need > fallbackBytes) {
		uint8_t* next = realloc(fallbackPixels, need);
		if (!next) {
			return false;
		}
		fallbackPixels = next;
		fallbackBytes = need;
	}
	vkBindFramebuffer(GL_READ_FRAMEBUFFER, vkFbo);
	vkReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, fallbackPixels);

	if (!fallbackTex) {
		gl.GenTextures(1, &fallbackTex);
		gl.GenFramebuffers(1, &fallbackFbo);
	}
	gl.BindTexture(GL_TEXTURE_2D, fallbackTex);
	if (width != fallbackWidth || height != fallbackHeight) {
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		gl.BindFramebuffer(GL_READ_FRAMEBUFFER, fallbackFbo);
		gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fallbackTex, 0);
		fallbackWidth = width;
		fallbackHeight = height;
	}
	gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
	gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, fallbackPixels);

	gl.Disable(GL_SCISSOR_TEST);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, fallbackFbo);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFramebuffer);
	gl.BlitFramebuffer(0, 0, width, height, 0, flip ? height : 0, width, flip ? 0 : height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	return true;
}

bool glPresentShow(unsigned vkFbo, unsigned targetFramebuffer, int width, int height, bool flip) {
	if (!ready || width <= 0 || height <= 0) {
		return false;
	}
	if (sharing) {
		struct VkglSharedImage shared;
		unsigned index = 0;
		if (vkglPictureShared(&shared, &index)) {
			struct Slot* s = &slots[index % SLOTS];
			if (s->serial != shared.serial || !s->framebuffer) {
				if (!importSlot(s, &shared)) {
					for (int i = 0; i < SLOTS; ++i) {
						freeSlot(&slots[i]);
					}
					sharing = false;
				}
			}
			if (sharing && s->framebuffer) {
				gl.Disable(GL_SCISSOR_TEST);
				gl.BindFramebuffer(GL_READ_FRAMEBUFFER, s->framebuffer);
				gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFramebuffer);
				gl.BlitFramebuffer(0, 0, width, height, 0, flip ? height : 0, width, flip ? 0 : height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
				return true;
			}
		} else {
			sharing = false;
		}
	}
	return showFallback(vkFbo, targetFramebuffer, width, height, flip);
}

#endif
