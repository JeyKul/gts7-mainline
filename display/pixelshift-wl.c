// SPDX-License-Identifier: MIT
/*
 * gts7xl-pixelshift-wl: OLED pixel shift for the Galaxy Tab S7+ (any
 * wlr-layer-shell compositor, KDE Plasma also over the lock screen).
 *
 * A click-through overlay over the built-in panel switches a share of its pixels
 * off (black is off on OLED) in a fine pattern, and moves the pattern every few
 * seconds, so every pixel gets the same rest: a static image (panel, clock, tray)
 * wears the panel less, and fewer lit pixels draw less current at the same
 * backlight.
 *
 *   light   1 pixel in 4 off (2x2 cell, the off pixel walks around the cell)
 *   medium  1 pixel in 2 off (checkerboard, alternating)
 *
 * Out of the way while the fingerprint sensor is lit (FINGER DOWN to FINGER UP
 * on gts7xl-fpbridge's events socket, as a plain listener): the pattern would
 * take light from the sensor.
 *
 * The buffer is at the output's real pixels (fractional scale + viewporter): a
 * logical-size buffer would be scaled and the pattern smeared into plain grey.
 *
 * Settings, the user's file over the system one, reloaded when either changes:
 *   /etc/gts7xl/pixelshift.conf, ~/.config/gts7xl/pixelshift.conf
 *   PIXELSHIFT=off|light|medium
 *   INTERVAL=<seconds between shifts, 5..3600>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "kde-lockscreen-overlay-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"

#define SYS_CONF_DIR "/etc/gts7xl"
#define FP_EVENTS "/run/gts7xl-fp/events.sock"
#define CONF_NAME "pixelshift.conf"

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct kde_lockscreen_overlay_v1 *lock_overlay;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fscale_mgr;

/* The built-in panel's wl_output, by name (DSI-1) */
struct output {
	struct wl_output *o;
	uint32_t id;
	char name[64];
	struct output *next;
};
static struct output *outputs;
static struct wl_output *panel;

static struct wl_surface *surf;
static struct zwlr_layer_surface_v1 *lsurf;
static struct wp_viewport *viewport;
static struct wp_fractional_scale_v1 *fscale;
static double scale = 1;
static int width, height;		/* logical */
static int bw, bh;			/* buffer, output pixels */

/* The buffer on screen (about 20 MB, so only the current phase) */
static struct wl_buffer *buf;
static int phase, buf_phase = -1, buf_released;

enum { OFF, LIGHT, MEDIUM };
static int mode = OFF, interval = 60;
static char user_conf_dir[PATH_MAX];
static int fp_fd = -1, finger;
static char fp_line[128];
static size_t fp_len;

static void conf_read(const char *path, int *m, int *iv)
{
	FILE *f = fopen(path, "r");
	char l[256];

	if (!f)
		return;
	while (fgets(l, sizeof(l), f)) {
		char *v = strchr(l, '=');

		if (l[0] == '#' || !v)
			continue;
		*v++ = 0;
		v[strcspn(v, " \t\r\n#")] = 0;
		if (*v == '"' || *v == '\'') {
			v++;
			v[strcspn(v, "\"'")] = 0;
		}
		if (!strcmp(l, "PIXELSHIFT"))
			*m = !strcmp(v, "light") ? LIGHT : !strcmp(v, "medium") ? MEDIUM : OFF;
		else if (!strcmp(l, "INTERVAL") && atoi(v) > 0)
			*iv = atoi(v) < 5 ? 5 : atoi(v) > 3600 ? 3600 : atoi(v);
	}
	fclose(f);
}

static int phases(void)
{
	return mode == LIGHT ? 4 : mode == MEDIUM ? 2 : 0;
}

/* Is pixel (x, y) off in this phase? Light: the off pixel of each 2x2 cell
 * goes round the cell (0,0) (1,1) (1,0) (0,1), so neighbours never stay off
 * twice in a row */
static int pixel_off(int x, int y, int p)
{
	static const int lx[4] = { 0, 1, 1, 0 }, ly[4] = { 0, 1, 0, 1 };

	if (mode == MEDIUM)
		return ((x + y) & 1) == p;
	return (x & 1) == lx[p] && (y & 1) == ly[p];
}

static void free_buffers(void)
{
	if (buf)
		wl_buffer_destroy(buf);
	buf = NULL;
	buf_phase = -1;
	buf_released = 0;
}

/* An old buffer goes once the compositor lets go of it */
static void buf_release(void *data, struct wl_buffer *b)
{
	if (b == buf)
		buf_released = 1;
	else
		wl_buffer_destroy(b);
}

static const struct wl_buffer_listener buf_listener = { .release = buf_release };

static struct wl_buffer *render(int p)
{
	int stride = bw * 4, size = stride * bh, fd;
	uint32_t *px;
	struct wl_shm_pool *pool;
	struct wl_buffer *b;

	fd = memfd_create("pixelshift", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) {
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (px == MAP_FAILED) {
		close(fd);
		return NULL;
	}
	/* premultiplied ARGB: opaque black or nothing */
	for (int y = 0; y < bh; y++)
		for (int x = 0; x < bw; x++)
			px[(size_t)y * bw + x] = pixel_off(x, y, p) ? 0xff000000 : 0;
	munmap(px, size);
	pool = wl_shm_create_pool(shm, fd, size);
	b = wl_shm_pool_create_buffer(pool, 0, bw, bh, stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	if (b)
		wl_buffer_add_listener(b, &buf_listener, NULL);
	return b;
}

static void draw(void)
{
	struct wl_region *none;
	struct wl_buffer *old = NULL;
	int old_released = 0;

	/* not before the first configure: a 0x0 viewport is a protocol error */
	if (!lsurf || width <= 0 || height <= 0 || bw <= 0 || bh <= 0 || !phases())
		return;
	phase %= phases();
	if (buf_phase != phase) {
		struct wl_buffer *b = render(phase);

		if (!b)
			return;
		old = buf;
		old_released = buf_released;
		buf = b;
		buf_phase = phase;
		buf_released = 0;
	}
	none = wl_compositor_create_region(comp);	/* empty: every touch goes through */
	wl_surface_set_input_region(surf, none);
	wl_region_destroy(none);
	wl_surface_attach(surf, buf, 0, 0);
	if (viewport)
		wp_viewport_set_destination(viewport, width, height);
	wl_surface_damage_buffer(surf, 0, 0, bw, bh);
	wl_surface_commit(surf);
	if (old && old_released)	/* else buf_release() does it */
		wl_buffer_destroy(old);
}

static void resize(void)
{
	free_buffers();
	bw = (int)lround(width * (viewport ? scale : 1));
	bh = (int)lround(height * (viewport ? scale : 1));
}

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if ((int)w != width || (int)h != height || !buf) {
		width = w;
		height = h;
		resize();
	}
	draw();
}

static void unmap(void);

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	unmap();
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure,
	.closed = ls_closed,
};

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *f, uint32_t s120)
{
	if (s120 / 120.0 == scale)
		return;
	scale = s120 / 120.0;
	if (width > 0) {
		resize();
		draw();
	}
}

static const struct wp_fractional_scale_v1_listener fscale_listener = { .preferred_scale = preferred_scale };

static void map(void)
{
	if (lsurf)
		return;
	surf = wl_compositor_create_surface(comp);
	lsurf = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surf, panel,
						      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "gts7xl-pixelshift");
	if (lock_overlay)
		kde_lockscreen_overlay_v1_allow(lock_overlay, surf);
	zwlr_layer_surface_v1_add_listener(lsurf, &ls_listener, NULL);
	if (viewporter && fscale_mgr) {
		viewport = wp_viewporter_get_viewport(viewporter, surf);
		fscale = wp_fractional_scale_manager_v1_get_fractional_scale(fscale_mgr, surf);
		wp_fractional_scale_v1_add_listener(fscale, &fscale_listener, NULL);
	}
	zwlr_layer_surface_v1_set_anchor(lsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
					 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(lsurf, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(lsurf, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
	width = height = bw = bh = 0;
	free_buffers();
	wl_surface_commit(surf);
}

static void unmap(void)
{
	if (fscale)
		wp_fractional_scale_v1_destroy(fscale);
	if (viewport)
		wp_viewport_destroy(viewport);
	if (lsurf)
		zwlr_layer_surface_v1_destroy(lsurf);
	if (surf)
		wl_surface_destroy(surf);
	fscale = NULL;
	viewport = NULL;
	lsurf = NULL;
	surf = NULL;
	free_buffers();
}

/* Read both files and map, unmap or redraw to match */
static void apply(void)
{
	char path[PATH_MAX + 32];
	int m = OFF, iv = 60, old = mode;

	conf_read(SYS_CONF_DIR "/" CONF_NAME, &m, &iv);
	if (user_conf_dir[0]) {
		snprintf(path, sizeof(path), "%s/%s", user_conf_dir, CONF_NAME);
		conf_read(path, &m, &iv);
	}
	mode = m;
	interval = iv;
	if (mode == OFF || finger) {
		unmap();
		return;
	}
	if (!lsurf) {
		map();
		return;
	}
	if (mode != old) {
		free_buffers();
		draw();
	}
}

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
			 int32_t sub, const char *make, const char *model, int32_t t) {}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void out_done(void *d, struct wl_output *o) {}
static void out_scale(void *d, struct wl_output *o, int32_t f) {}
static void out_name(void *d, struct wl_output *o, const char *name)
{
	struct output *op = d;

	snprintf(op->name, sizeof(op->name), "%s", name);
}
static void out_desc(void *d, struct wl_output *o, const char *desc) {}

static const struct wl_output_listener out_listener = {
	out_geometry, out_mode, out_done, out_scale, out_name, out_desc,
};

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, wl_compositor_interface.name))
		comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name))
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
		layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wp_viewporter_interface.name))
		viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
	else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name))
		fscale_mgr = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
	else if (!strcmp(iface, kde_lockscreen_overlay_v1_interface.name))
		lock_overlay = wl_registry_bind(r, name, &kde_lockscreen_overlay_v1_interface, 1);
	else if (!strcmp(iface, wl_output_interface.name) && ver >= 4) {
		struct output *op = calloc(1, sizeof(*op));

		op->id = name;
		op->o = wl_registry_bind(r, name, &wl_output_interface, 4);
		wl_output_add_listener(op->o, &out_listener, op);
		op->next = outputs;
		outputs = op;
	}
}

static void reg_remove(void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void fp_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };

	fp_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	strcpy(a.sun_path, FP_EVENTS);
	if (connect(fp_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fp_fd);
		fp_fd = -1;
	}
	fp_len = 0;
}

static void fp_event(const char *l)
{
	int f = finger;

	if (!strcmp(l, "FINGER DOWN"))
		f = 1;
	else if (!strcmp(l, "FINGER UP") || !strcmp(l, "ACTIVE 0"))
		f = 0;
	if (f != finger) {
		finger = f;
		apply();
	}
}

static void fp_read(void)
{
	char b[256];
	ssize_t n = read(fp_fd, b, sizeof(b));

	if (n <= 0) {
		close(fp_fd);
		fp_fd = -1;
		fp_event("ACTIVE 0");
		return;
	}
	for (ssize_t i = 0; i < n; i++) {
		if (b[i] == '\n') {
			fp_line[fp_len] = 0;
			fp_event(fp_line);
			fp_len = 0;
		} else if (fp_len < sizeof(fp_line) - 1) {
			fp_line[fp_len++] = b[i];
		}
	}
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void)
{
	const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	int in_fd;
	double next, fp_retry = 0;

	dpy = wl_display_connect(NULL);
	if (!dpy) {
		fprintf(stderr, "pixelshift-wl: no Wayland display\n");
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(dpy), &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	wl_display_roundtrip(dpy);		/* the outputs' names */
	if (!comp || !shm || !layer_shell) {
		fprintf(stderr, "pixelshift-wl: compositor lacks wlr-layer-shell\n");
		return 1;
	}
	for (struct output *op = outputs; op; op = op->next)
		if (!strncmp(op->name, "DSI", 3))
			panel = op->o;
	if (!panel)
		fprintf(stderr, "pixelshift-wl: no DSI output, using the compositor's choice\n");

	if (xdg && *xdg)
		snprintf(user_conf_dir, sizeof(user_conf_dir), "%s/gts7xl", xdg);
	else if (home)
		snprintf(user_conf_dir, sizeof(user_conf_dir), "%s/.config/gts7xl", home);
	in_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (in_fd >= 0) {
		inotify_add_watch(in_fd, SYS_CONF_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
		if (user_conf_dir[0]) {
			char parent[PATH_MAX];

			/* the user dir may not exist yet: watch ~/.config too */
			snprintf(parent, sizeof(parent), "%s", user_conf_dir);
			*strrchr(parent, '/') = 0;
			inotify_add_watch(in_fd, parent, IN_CREATE | IN_MOVED_TO);
			inotify_add_watch(in_fd, user_conf_dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
		}
	}
	apply();
	next = now() + interval;

	for (;;) {
		struct pollfd p[3] = {
			{ wl_display_get_fd(dpy), POLLIN, 0 },
			{ in_fd, POLLIN, 0 },
			{ -1, POLLIN, 0 },
		};
		int timeout = mode == OFF || finger ? -1 : (int)((next - now()) * 1000);

		if (mode != OFF && !finger && timeout < 0)
			timeout = 0;		/* overdue */

		/* The bridge may start later or restart: retry every 5 s while on */
		if (fp_fd < 0 && mode != OFF && now() >= fp_retry) {
			fp_connect();
			fp_retry = now() + 5;
		}
		p[2].fd = fp_fd;
		if (fp_fd < 0 && mode != OFF && (timeout < 0 || timeout > 5000))
			timeout = 5000;

		while (wl_display_prepare_read(dpy) != 0)
			wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		if (poll(p, 3, timeout) < 0 && errno != EINTR) {
			wl_display_cancel_read(dpy);
			return 1;
		}
		if (p[0].revents & POLLIN) {
			if (wl_display_read_events(dpy) < 0)
				return 1;
		} else {
			wl_display_cancel_read(dpy);
		}
		if (wl_display_dispatch_pending(dpy) < 0)
			return 1;
		if (in_fd >= 0 && (p[1].revents & POLLIN)) {
			char b[4096];

			while (read(in_fd, b, sizeof(b)) > 0)
				;
			if (user_conf_dir[0])	/* (re)created: watch it from now on */
				inotify_add_watch(in_fd, user_conf_dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
			apply();
			next = now() + interval;
		}
		if (fp_fd >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR)))
			fp_read();
		if (mode != OFF && !finger && now() >= next) {
			phase = (phase + 1) % phases();
			draw();
			next = now() + interval;
		}
	}
}
