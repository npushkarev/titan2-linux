// SPDX-License-Identifier: GPL-2.0-only
/*
 * Render Lomiri at half size and let Weston scale the picture up. Use with Weston's [output] scale=2,
 * and load it only into /usr/bin/lomiri.
 *
 * Mir's Wayland platform makes its EGL window (logical size * wl_output scale), so with the host's
 * scale hidden it renders 720x720. qtmir needs the mode to equal the logical size, so divide that too.
 * Mir binds wl_output at version 2 or lower, so its listener has exactly these four slots.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define FACTOR 2

struct wl_proxy;

struct output_listener {
	void (*geometry)(void *, void *, int32_t, int32_t, int32_t, int32_t, int32_t,
			 const char *, const char *, int32_t);
	void (*mode)(void *, void *, uint32_t, int32_t, int32_t, int32_t);
	void (*done)(void *, void *);
	void (*scale)(void *, void *, int32_t);
};

static struct output_listener mir;
static struct output_listener ours;

static void on_mode(void *data, void *output, uint32_t flags, int32_t width, int32_t height,
		    int32_t refresh)
{
	mir.mode(data, output, flags, width / FACTOR, height / FACTOR, refresh);
}

static void on_scale(void *data, void *output, int32_t factor)
{
	/* Mir keeps its initial scale of 1. */
	(void)data;
	(void)output;
	(void)factor;
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void), void *data)
{
	static int (*add)(struct wl_proxy *, void (**)(void), void *);
	static const char *(*get_class)(struct wl_proxy *);

	if (!add) {
		add = (int (*)(struct wl_proxy *, void (**)(void), void *))
			dlsym(RTLD_NEXT, "wl_proxy_add_listener");
		get_class = (const char *(*)(struct wl_proxy *))
			dlsym(RTLD_NEXT, "wl_proxy_get_class");
	}
	if (strcmp(get_class(proxy), "wl_output") == 0) {
		memcpy(&mir, implementation, sizeof(mir));
		ours = mir;
		ours.mode = on_mode;
		ours.scale = on_scale;
		implementation = (void (**)(void))&ours;
	}
	return add(proxy, implementation, data);
}

/* Lomiri's children, such as Xwayland, must see real outputs. */
__attribute__((constructor)) static void keep_out_of_children(void)
{
	unsetenv("LD_PRELOAD");
}
