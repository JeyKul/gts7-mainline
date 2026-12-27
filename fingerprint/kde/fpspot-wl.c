// SPDX-License-Identifier: MIT
/*
 * gts7xl-fpspot-wl: lights the Galaxy Tab S7+'s under-display fingerprint sensor
 * on KDE Plasma (any wlr-layer-shell compositor), also over the lock screen.
 *
 * While gts7xl-fpbridge runs an enroll or verify it broadcasts ACTIVE 1 on its
 * events socket; this maps an overlay layer surface with a square over the sensor
 * (above the charging port). On FINGER DOWN everything else goes dark and the
 * sensor area white. Touches come from the bridge (it watches the touchscreen),
 * so the overlay says PASSIVE 1; its input region only takes the sensor area.
 *
 * No flash: both images are rendered when the bridge goes active, so a touch
 * only swaps buffers. The dark mask is 1 - current/max brightness opaque, so at
 * full brightness the rest of the screen looks as bright as before. The bridge
 * raises the backlight only after this answers LIT (the dark frame is on screen;
 * SYNC 1 in the hello), and lowers it before FINGER UP.
 *
 * KWin hides every surface but the greeter while locked, except ones allowed by
 * kde_lockscreen_overlay_v1, a restricted interface: KWin grants it to this
 * executable through X-KDE-Wayland-Interfaces in its .desktop file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#define EVENTS "/run/gts7xl-fp/events.sock"
#define BL "/sys/class/backlight/ae94000.dsi.0/"
/* Samsung's fingerprint icon, rendered by fp-icon from the stock firmware */
#define ICON "/var/lib/gts7xl-fp-ui/sensor.argb"
/* Panel in its native orientation: 2800x1752, sensor 13.3 mm from the
 * charging-port edge, vertically centred, 9.1 mm across */
#define PANEL_W 2800.0
#define PANEL_H 1752.0
#define PX_PER_MM (2800.0 / 267.0)
#define SENSOR_X (PANEL_W - 13.3 * PX_PER_MM)
#define SENSOR_Y (PANEL_H / 2)
#define SENSOR_D (9.1 * PX_PER_MM)

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct kde_lockscreen_overlay_v1 *lock_overlay;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *fscale_mgr;
static struct wp_viewport *viewport;
static struct wp_fractional_scale_v1 *fscale;
/* Render at the output's real pixels: with KDE's 2.15 scale a logical-size
 * buffer is upscaled and every edge goes soft */
static double scale = 1;
static int bw, bh;			/* buffer size, output pixels */

static struct wl_surface *surf;
static struct zwlr_layer_surface_v1 *lsurf;
static struct wl_buffer *buf;		/* the one attached */
static struct wl_buffer *b_idle, *b_lit;	/* rendered once per activation */
static int width, height;
static int active, lit, lit_level = -1;
static double sx, sy, sd;		/* sensor centre and size, surface coordinates */

static int ev_fd = -1;
static char line[256];
static size_t line_len;

static void sendline(const char *s)
{
	if (ev_fd >= 0 && write(ev_fd, s, strlen(s)) < 0)
		;
}

/* KScreen's rotation of the built-in panel: 1 none, 2 left, 4 inverted, 8 right */
static int rotation(void)
{
	FILE *p = popen("kscreen-doctor -o 2>/dev/null", "r");
	char l[512];
	int dsi = 0, rot = 1;

	if (!p)
		return 1;
	while (fgets(l, sizeof(l), p)) {
		char clean[512], *o = clean;

		for (char *c = l; *c && o < clean + sizeof(clean) - 1; c++) {
			if (*c == 0x1b) {		/* drop colour escapes */
				while (*c && *c != 'm')
					c++;
				if (!*c)
					break;
				continue;
			}
			*o++ = *c;
		}
		*o = 0;
		if (strstr(clean, "Output:"))
			dsi = strstr(clean, "DSI") != NULL;
		else if (dsi && strstr(clean, "Rotation:"))
			rot = atoi(strstr(clean, "Rotation:") + 9);
	}
	pclose(p);
	return rot;
}

static void place(void)
{
	double x, y, k;

	switch (rotation()) {
	case 2: x = PANEL_H - SENSOR_Y; y = SENSOR_X; break;		/* port at the bottom */
	case 4: x = PANEL_W - SENSOR_X; y = PANEL_H - SENSOR_Y; break;
	case 8: x = SENSOR_Y; y = PANEL_W - SENSOR_X; break;		/* port at the top */
	default: x = SENSOR_X; y = SENSOR_Y;
	}
	k = (bw > bh ? bw : bh) / PANEL_W;			/* buffer px per panel px */
	sx = x * k;
	sy = y * k;
	sd = SENSOR_D * k;
}

static uint32_t *icon;
static int icon_w, icon_h;

static void load_icon(void)
{
	FILE *f = fopen(ICON, "rb");
	int w, h;

	free(icon);
	icon = NULL;
	if (!f)
		return;
	if (fscanf(f, "%d %d", &w, &h) == 2 && fgetc(f) == '\n' && w > 0 && h > 0 && w <= 2048 && h <= 2048) {
		icon = malloc((size_t)w * h * 4);
		if (icon && fread(icon, 4, (size_t)w * h, f) == (size_t)w * h) {
			icon_w = w;
			icon_h = h;
		} else {
			free(icon);
			icon = NULL;
		}
	}
	fclose(f);
}

/* Bilinear sample of the premultiplied icon at (u, v) in [0, 1) */
static uint32_t icon_at(double u, double v)
{
	double x = u * icon_w - 0.5, y = v * icon_h - 0.5;
	int x0 = (int)floor(x), y0 = (int)floor(y);
	double fx = x - x0, fy = y - y0;
	uint32_t out = 0;

	for (int c = 0; c < 32; c += 8) {
		double acc = 0;

		for (int j = 0; j < 2; j++)
			for (int i = 0; i < 2; i++) {
				int xi = x0 + i, yj = y0 + j;
				double wgt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);

				if (xi >= 0 && yj >= 0 && xi < icon_w && yj < icon_h)
					acc += wgt * ((icon[yj * icon_w + xi] >> c) & 0xff);
			}
		out |= (uint32_t)lround(acc) << c;
	}
	return out;
}

/* The icon over one output pixel (u, v: its centre, du: its width, in icon units
 * 0..1): 4x4 bilinear samples, so thin lines stay smooth when scaled down */
static uint32_t icon_px(double u, double v, double du)
{
	double acc[4] = { 0 };
	uint32_t out = 0;

	for (int j = 0; j < 4; j++)
		for (int i = 0; i < 4; i++) {
			uint32_t c = icon_at(u + du * ((i + 0.5) / 4 - 0.5), v + du * ((j + 0.5) / 4 - 0.5));

			for (int k = 0; k < 4; k++)
				acc[k] += (c >> (8 * k)) & 0xff;
		}
	for (int k = 0; k < 4; k++)
		out |= (uint32_t)lround(acc[k] / 16) << (8 * k);
	return out;
}

static int read_int(const char *path)
{
	FILE *f = fopen(path, "r");
	int v = -1;

	if (f) {
		if (fscanf(f, "%d", &v) != 1)
			v = -1;
		fclose(f);
	}
	return v;
}

/* Opacity of the dark mask that keeps the rest of the screen as bright at full
 * backlight as it was at the current level (the panel is close to linear) */
static uint32_t mask_alpha(int level)
{
	int max = read_int(BL "max_brightness");
	double t;

	if (level < 0 || max <= 0)
		return 0xb3;
	/*
	 * What the rest of the screen lets through at full backlight, so it looks as
	 * bright as before the backlight went up. Measured on this panel with a
	 * camera at fixed exposure (gray test image, matched by bisection):
	 * 0.20 at level 1, 0.23 at 16, 0.28 at 64, 0.435 at 256, 0.75 at 1024,
	 * 1 at 2047; t = 0.2 + 0.8 * (level/max)^0.57 fits all of them
	 */
	t = 0.2 + 0.8 * pow((double)level / max, 0.57);
	/* With the panel's HBM the bridge goes to 500 instead of 420 nit */
	if (access(BL "device/hbm", W_OK) == 0)
		t *= 420.0 / 500.0;
	if (t > 1)
		t = 1;
	return (uint32_t)lround((1 - t) * 255.0);
}

static void free_buffers(void)
{
	if (b_idle)
		wl_buffer_destroy(b_idle);
	if (b_lit)
		wl_buffer_destroy(b_lit);
	b_idle = b_lit = buf = NULL;
	lit_level = -1;
}

static struct wl_buffer *render(int is_lit, int level)
{
	int stride = bw * 4, size = stride * bh, fd;
	uint32_t *px;
	struct wl_shm_pool *pool;
	struct wl_buffer *b;

	fd = memfd_create("fpspot", MFD_CLOEXEC);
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
	/* premultiplied ARGB */
	if (is_lit) {
		double r = sd * 1.1;
		uint32_t dark = mask_alpha(level) << 24;
		int x0 = (int)(sx - r) - 1, x1 = (int)(sx + r) + 2;

		for (int y = 0; y < bh; y++) {
			uint32_t *row = px + (size_t)y * bw;
			double dy = y + 0.5 - sy;

			for (int x = 0; x < bw; x++)
				row[x] = dark;
			if (fabs(dy) > r)
				continue;
			for (int x = x0 < 0 ? 0 : x0; x < x1 && x < bw; x++)
				if (hypot(x + 0.5 - sx, dy) <= r)
					row[x] = 0xffffffff;
		}
	} else if (icon) {
		/* Samsung's fingerprint icon over the sensor, on a soft dark disc */
		double R = sd * 0.8, side = sd * 1.15;
		int x0 = (int)(sx - R) - 1, x1 = (int)(sx + R) + 2, y0 = (int)(sy - R) - 1, y1 = (int)(sy + R) + 2;

		memset(px, 0, size);
		for (int y = y0 < 0 ? 0 : y0; y < y1 && y < bh; y++)
			for (int x = x0 < 0 ? 0 : x0; x < x1 && x < bw; x++) {
				double dx = x + 0.5 - sx, dy = y + 0.5 - sy, d = hypot(dx, dy);
				uint32_t back = d <= R ? 0x59u << 24 : 0, fg = 0;
				double u = dx / side + 0.5, v = dy / side + 0.5;

				if (u >= 0 && v >= 0 && u < 1 && v < 1)
					fg = icon_px(u, v, 1.0 / side);
				if (fg || back) {
					/* fg over back, premultiplied */
					uint32_t fa = fg >> 24, ba = back >> 24;
					uint32_t a = fa + ba * (255 - fa) / 255;

					px[(size_t)y * bw + x] = (a << 24) | (fg & 0xffffff);
				}
			}
	} else {
		int h = (int)(sd / 2), x0 = (int)sx - h, y0 = (int)sy - h, bw = 2;

		memset(px, 0, size);
		for (int y = y0; y < y0 + 2 * h; y++)
			for (int x = x0; x < x0 + 2 * h; x++) {
				int edge = x < x0 + bw || x >= x0 + 2 * h - bw || y < y0 + bw || y >= y0 + 2 * h - bw;

				if (x >= 0 && y >= 0 && x < bw && y < bh)
					px[(size_t)y * bw + x] = edge ? 0xd9d9d9d9 : 0x1a1a1a1a;
			}
	}
	munmap(px, size);
	pool = wl_shm_create_pool(shm, fd, size);
	b = wl_shm_pool_create_buffer(pool, 0, bw, bh, stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return b;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
	wl_callback_destroy(cb);
	if (lit)
		sendline("LIT\n");		/* the dark frame is up: raise the backlight now */
}

static const struct wl_callback_listener frame_listener = { .done = frame_done };

static void draw(void)
{
	struct wl_region *in;

	if (!lsurf || bw <= 0 || bh <= 0)
		return;
	if (!b_idle)
		b_idle = render(0, -1);
	if (lit) {
		int level = read_int(BL "brightness");

		/* Normally rendered ahead (ACTIVE 1); again only if the brightness moved */
		if (!b_lit || level != lit_level) {
			if (b_lit && b_lit != buf)
				wl_buffer_destroy(b_lit);
			b_lit = render(1, level);
			lit_level = level;
		}
	}
	buf = lit ? b_lit : b_idle;
	if (!buf)
		return;

	/* Input only on the sensor (lit: everywhere, the finger is down anyway) */
	in = wl_compositor_create_region(comp);
	if (lit) {
		wl_region_add(in, 0, 0, width, height);
	} else {
		int r = (int)(sd * 1.6 / scale);

		wl_region_add(in, (int)(sx / scale) - r, (int)(sy / scale) - r, 2 * r, 2 * r);
	}
	wl_surface_set_input_region(surf, in);
	wl_region_destroy(in);

	wl_surface_attach(surf, buf, 0, 0);
	if (viewport)
		wp_viewport_set_destination(viewport, width, height);
	wl_surface_damage_buffer(surf, 0, 0, bw, bh);
	if (lit)
		wl_callback_add_listener(wl_surface_frame(surf), &frame_listener, NULL);
	wl_surface_commit(surf);
}

/* Render the lit image ahead of the touch, for the brightness in effect now */
static void prepare(void)
{
	int level = read_int(BL "brightness");

	if (!lsurf || bw <= 0 || bh <= 0)
		return;
	if (!b_idle)
		b_idle = render(0, -1);
	if (!b_lit || level != lit_level) {
		if (b_lit && b_lit != buf)
			wl_buffer_destroy(b_lit);
		b_lit = render(1, level);
		lit_level = level;
	}
}

static void resize(void)
{
	double k = viewport ? scale : 1;

	free_buffers();
	bw = (int)lround(width * k);
	bh = (int)lround(height * k);
	place();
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
	prepare();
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
		prepare();
	}
}

static const struct wp_fractional_scale_v1_listener fscale_listener = { .preferred_scale = preferred_scale };

static void map(void)
{
	if (lsurf)
		return;
	surf = wl_compositor_create_surface(comp);
	lsurf = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surf, NULL,
						      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "gts7xl-fpspot");
	/* While unmapped, but after the role: KWin ignores it for a surface it has
	 * no window for yet */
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
	width = height = 0;
	free_buffers();
	wl_surface_commit(surf);
}

static void unmap(void)
{
	if (fscale)
		wp_fractional_scale_v1_destroy(fscale);
	if (viewport)
		wp_viewport_destroy(viewport);
	fscale = NULL;
	viewport = NULL;
	if (lsurf)
		zwlr_layer_surface_v1_destroy(lsurf);
	if (surf)
		wl_surface_destroy(surf);
	lsurf = NULL;
	surf = NULL;
	free_buffers();
}

static void event(const char *l)
{
	if (!strcmp(l, "ACTIVE 1")) {
		active = 1;
		load_icon();
		lit = 0;
		map();
		if (width) {
			resize();
			draw();
			prepare();
		}
	} else if (!strcmp(l, "ACTIVE 0")) {
		active = lit = 0;
		unmap();
	} else if (!strcmp(l, "FINGER DOWN") && active) {
		lit = 1;
		draw();
	} else if (!strcmp(l, "FINGER UP") && active) {
		lit = 0;
		draw();
	}
}

static void ev_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };

	ev_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	strcpy(a.sun_path, EVENTS);
	if (connect(ev_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(ev_fd);
		ev_fd = -1;
		return;
	}
	line_len = 0;
	sendline("HELLO\nPASSIVE 1\nSYNC 1\n");
}

static void ev_read(void)
{
	char b[256];
	ssize_t n = read(ev_fd, b, sizeof(b));

	if (n <= 0) {
		close(ev_fd);
		ev_fd = -1;
		event("ACTIVE 0");
		return;
	}
	for (ssize_t i = 0; i < n; i++) {
		if (b[i] == '\n') {
			line[line_len] = 0;
			event(line);
			line_len = 0;
		} else if (line_len < sizeof(line) - 1) {
			line[line_len++] = b[i];
		}
	}
}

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
}

static void reg_remove(void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

int main(void)
{
	dpy = wl_display_connect(NULL);
	if (!dpy) {
		fprintf(stderr, "fpspot-wl: no Wayland display\n");
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(dpy), &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !layer_shell) {
		fprintf(stderr, "fpspot-wl: compositor lacks wlr-layer-shell\n");
		return 1;
	}
	if (!lock_overlay)
		fprintf(stderr, "fpspot-wl: no kde_lockscreen_overlay_v1, hidden while locked\n");

	for (;;) {
		struct pollfd p[2] = {
			{ wl_display_get_fd(dpy), POLLIN, 0 },
			{ ev_fd, POLLIN, 0 },
		};

		if (ev_fd < 0)
			ev_connect();
		p[1].fd = ev_fd;
		while (wl_display_prepare_read(dpy) != 0)
			wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		if (poll(p, 2, ev_fd < 0 ? 3000 : -1) < 0 && errno != EINTR) {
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
		if (ev_fd >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR)))
			ev_read();
	}
}
