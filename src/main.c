/*
 * yukino -- portable screenshot utility
 * Copyright (C) 2026 Paper
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_render.h>

#include "yukino.h"

#ifdef YUKINO_LAYER_SHELL
# include "layer_shell.h"
#endif

#include <limits.h>
#include <stdio.h>
#ifdef HAVE_FORK
# include <unistd.h>
#endif

#include <getopt.h>

#ifdef YUKINO_FOUNDATION
void mac_set_window_always_on_top(SDL_Window *win);
int mac_copy_png(const void *data, size_t len);
#endif

/* ------------------------------------------------------------------------ */
/* grab the whole screen and shove it into a SDL_Surface */

static SDL_Surface *sdl_screenshot(
	yukino_connection_t *conn, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	/* Humpty dumpty sat on a wall */
	SDL_Surface *sur;
	yukino_screenshot_t *s;
	unsigned char *px;
	yukino_result_t r;

	if (yukino_screenshot_create(conn, &s, x, y, w, h) < 0)
		return NULL;

	/* Retrieve the actual resolution and use that to allocate our surface */
	if (yukino_screenshot_resolution(conn, s, &w, &h) < 0) {
		yukino_screenshot_delete(conn, s);
		return NULL;
	}

	sur = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGB24);
	if (!sur) {
		yukino_screenshot_delete(conn, s);
		return NULL;
	}

	/* Reel it in */
	px = sur->pixels;
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++)
			if ((r = yukino_screenshot_read(conn, s, px + (x * 3))) < 0)
				goto err;
		px += sur->pitch;
	}
err:
	yukino_screenshot_delete(conn, s);

	if (r < 0) {
		SDL_DestroySurface(sur);
		return NULL;
	}

	return sur;
}

/* Takes a screenshot of the whole desktop */
static SDL_Surface *sdl_screenshot_display(yukino_connection_t *conn)
{
	return sdl_screenshot(conn, 0, 0, YUKINO_SCREENSHOT_DESKTOP_RESOLUTION,
		YUKINO_SCREENSHOT_DESKTOP_RESOLUTION);
}

/* ------------------------------------------------------------------------ */
/* save a portion of an SDL_Surface into a .png (or, really anything) file */

static yukino_result_t sdl_take_cb(void *conn, uint32_t x, uint32_t y,
	uint32_t w, uint32_t h, yukino_pixel_proc_t pixel_func, void *userdata)
{
	SDL_Surface *sur = conn;
	unsigned char *px;
	uint32_t i, j;
	yukino_result_t r;

	/* XXX need to make sure width/height are ok */
	px = sur->pixels;

	/* go go go */
	px += x * 3;
	px += y * sur->pitch;

	for (i = 0; i < h; i++) {
		for (j = 0; j < w; j++) {
			unsigned char rgb[3];

			memcpy(rgb, px + j * 3, 3);

			if ((r = pixel_func(userdata, rgb)) < 0)
				return r;
		}
		px += sur->pitch;
	}

	return YUKINO_RESULT_OK;
}

static yukino_result_t iostream_write_cb(
	void *opaque, const void *data, size_t sz)
{
	if (SDL_WriteIO(opaque, data, sz) != sz)
		return YUKINO_RESULT_FILE_ERROR;
	return YUKINO_RESULT_OK;
}

static void sdl_write_surface_to_png_io(
	SDL_IOStream *fp, SDL_Surface *sur, const yukino_rect_t *rect)
{
	yukino_write_png(rect->x, rect->y, rect->w, rect->h, iostream_write_cb, fp,
		sdl_take_cb, sur);
}

static void sdl_write_surface_to_png(
	const char *f, SDL_Surface *sur, const yukino_rect_t *rect)
{
	SDL_IOStream *fp;

	fp = SDL_IOFromFile(f, "wb");
	if (!fp)
		return; /* oops */

	/* fwd */
	sdl_write_surface_to_png_io(fp, sur, rect);

	SDL_CloseIO(fp);
}

/* ------------------------------------------------------------------------ */
/* file dialog */

struct dialog_cb {
	/* Only need the pointer */
	char *file;

	/* Gets signaled when the dialog callback is finished */
	SDL_Semaphore *sem;
};

static void dialog_cb(void *userdata, const char *const *filelist, int filter)
{
	volatile struct dialog_cb *c = (volatile struct dialog_cb *)userdata;

	if (filelist && *filelist)
		c->file = strdup(filelist[0]);

	SDL_SignalSemaphore(c->sem);
}

/* ------------------------------------------------------------------------ */
/* window shit */

/* window lookup ... */
struct window {
	yukino_window_t win;

	unsigned int have_rect : 1;
	unsigned int have_border : 1;

	/* 'border' is 'rect' with WM borders applied */
	yukino_rect_t rect;
	yukino_rect_t border;
};

static struct window *windows;
static size_t windows_size;
static size_t windows_alloc;

static void windows_fill(yukino_connection_t *conn)
{
	yukino_window_iter_t *wi;
	yukino_window_t win;

	if (yukino_window_iter_start(conn, NULL, &wi) < 0)
		return;

	while (yukino_window_iter(conn, wi, &win) == YUKINO_RESULT_OK) {
		struct window *w;

		/* allocate more space? */
		if (windows_size >= windows_alloc) {
			void *old = windows;

			windows_alloc = (windows_alloc) ? (windows_alloc * 2) : 16;
			windows = realloc(windows, windows_alloc * sizeof(*windows));

			if (!windows) {
				free(old);
				windows = NULL;
				windows_alloc = windows_size = 0;
				return;
			}
		}

		w = &windows[windows_size];

		w->have_rect = (yukino_window_position(conn, win, &w->rect) >= 0);
		w->have_border = (yukino_window_decorated_position(conn, win, &w->border) >= 0);

		if (!w->have_rect && !w->have_border)
			continue; /* Skip */

		w->win = win;

		windows_size++;
	}

	yukino_window_iter_end(conn, wi);
}

static yukino_result_t windows_query_at_point(
	int32_t x, int32_t y, yukino_rect_t *pr)
{
	/* there may be no window under the pointer -- in that case return
	 * YUKINO_RESULT_NONE */
	yukino_result_t r;
	size_t i;

	r = YUKINO_RESULT_NONE;

	for (i = 0; i < windows_size; i++) {
		struct window *win = &windows[i];

		/* check if our coordinates are inside the window */
		if (win->have_rect && yukino_rect_has_point(&win->rect, x, y)) {
			memcpy(pr, &win->rect, sizeof(yukino_rect_t));
			r = YUKINO_RESULT_OK;
		} else if (win->have_border && yukino_rect_has_point(&win->border, x, y)) {
			memcpy(pr, &win->border, sizeof(yukino_rect_t));
			r = YUKINO_RESULT_OK;
		}
	}

	return r;
}

/* ------------------------------------------------------------------------ */

static void fixup_xw(float *x, float *w, uint32_t m)
{
	if (*x < 0) {
		*w += *x;
		*x = 0;
	}

	if (*x + *w > m)
		*w = m - *x;
}

static void fixup(SDL_FRect *rect, SDL_Surface *sur)
{
	fixup_xw(&rect->x, &rect->w, sur->w);
	fixup_xw(&rect->y, &rect->h, sur->h);
}

/* for scaling points into pixels */
static void points_to_pixels(
	yukino_rect_t *out, const SDL_FRect *in, float density)
{
	out->x = SDL_lroundf(in->x * density);
	out->y = SDL_lroundf(in->y * density);
	out->w = SDL_lroundf(in->w * density);
	out->h = SDL_lroundf(in->h * density);
}

static void pixels_to_points(
	SDL_FRect *out, const yukino_rect_t *in, float density)
{
	out->x = in->x / density;
	out->y = in->y / density;
	out->w = in->w / density;
	out->h = in->h / density;
}

static int get_desktop_res(SDL_Rect *prect, int *rrn, int *rrd)
{
	SDL_DisplayID *disp;
	SDL_DisplayID disp_biggest = 0;
	int i, r, disp_biggest_set = 0;
	int32_t x0, x1, y0, y1;
	float rr = 0.0f;

	disp = SDL_GetDisplays(&r);
	if (!disp)
		return -1;

	x0 = y0 = INT32_MAX;
	x1 = y1 = INT32_MIN;

	for (i = 0; i < r; i++) {
		SDL_Rect rect;
		const SDL_DisplayMode *mode;

		mode = SDL_GetDesktopDisplayMode(disp[i]);
		if (mode && mode->refresh_rate >= rr) {
			rr = mode->refresh_rate;
			*rrn = mode->refresh_rate_numerator;
			*rrd = mode->refresh_rate_denominator;
		}

		if (!SDL_GetDisplayBounds(disp[i], &rect))
			continue;

		if (x0 > rect.x)
			x0 = rect.x;
		if (x1 < (rect.x + rect.w))
			x1 = (rect.x + rect.w);
		if (y0 > rect.y)
			y0 = rect.y;
		if (y1 < (rect.y + rect.h))
			y1 = (rect.y + rect.h);
	}

	prect->x = x0;
	prect->y = y0;
	prect->w = x1 - x0;
	prect->h = y1 - y0;

	SDL_free(disp);
	return r;
}

static int init_sdl_video(void)
{
	/*
	 * SDL is stupidly on the fence about supporting Wayland unless you have the
	 * wp-fifo-v1 protocol. I'll never get why; these devs are much more
	 * experienced then I and thus are most likely not wrong, but I just don't
	 * get it. It's about the "swapchain being starved" but. I've deployed so
	 * many handrolled wayland clients that either don't use wp-fifo-v1 or have
	 * been tested on compositors that don't have it, all tested on both a 60hz
	 * montior and my 144hz desktop monitor, and most of which use OpenGL or
	 * even Vulkan. And if there's an visual issue caused by this, I just do not
	 * notice it; it's at least not a big enough problem to warrant forcing it.
	 *
	 * Alas. We need Wayland specific features to operate on Wayland and thus we
	 * have to override their "decision".
	 */

	/* Checking for WAYLAND_DISPLAY is stupid, just brute force it and fallback
	 * if it fails --paper */
	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland");
	if (SDL_Init(SDL_INIT_VIDEO))
		return 1;
	SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);

	return SDL_Init(SDL_INIT_VIDEO);
}

static bool we_own_clipboard(void)
{
	const char *drv = SDL_GetCurrentVideoDriver();

	/* :) */
	return (!strcmp(drv, "wayland") || !strcmp(drv, "x11"));
}

struct clipboard_copy_data {
	size_t len;

	/* Fork off a new process to own the clipboard */
	unsigned int cleaned : 1;

	char data[];
};

/* It's stored right after the data */
#define CLIPBOARD_COPY_MIME(x) ((x)->data + (x)->len)

const void *SDLCALL clipboard_data_cb(
	void *userdata, const char *mime_type, size_t *size)
{
	struct clipboard_copy_data *cc = userdata;

	if (strcmp(mime_type, CLIPBOARD_COPY_MIME(cc)))
		return NULL;

	*size = cc->len;
	return cc->data;
}

void SDLCALL clipboard_cleanup_cb(void *userdata)
{
	struct clipboard_copy_data *cc = userdata;

	cc->cleaned = 1;
}

/* Blocks until a clipboard copy is done */
static void clipboard_block(struct clipboard_copy_data *cc)
{
	/* Have to run event handlers during this as well */
	SDL_Event ev;

	while (!cc->cleaned && SDL_WaitEvent(&ev))
		;
}

/* Inits SDL, copies, and blocks until we no longer own the clipboard.
 * Also frees the data itself. */
static void clipboard_do(struct clipboard_copy_data *cc)
{
	const char *mime;

	SDL_Init(SDL_INIT_VIDEO);

	mime = CLIPBOARD_COPY_MIME(cc);
#ifdef YUKINO_FOUNDATION
	/* Hack */
	if (!SDL_strcmp(SDL_GetCurrentVideoDriver(), "cocoa") && !SDL_strcmp(mime, "image/png")) {
		mac_copy_png(cc->data, cc->len);
	} else
#endif
	{
		SDL_SetClipboardData(clipboard_data_cb, clipboard_cleanup_cb, cc, &mime, 1);
	}

	/* Only block if we actually own the clipboard.
	 * This is only the case on X11 and Wayland. */
	if (we_own_clipboard())
		clipboard_block(cc);

	SDL_Quit();
}

int clipboard_copy(const void *data, size_t len, const char *mime)
{
	/* Well, we're gonna have to make an allocation anyway, might as well copy
	 * the data itself while we're at it */
	struct clipboard_copy_data *cc;
	size_t mime_len;
	SDL_Event ev;

	if (SDL_WasInit(0))
		return -1;

	mime_len = strlen(mime) + 1;

	cc = malloc(sizeof(*cc) + len + mime_len);
	if (!cc)
		return -1;

	cc->len = len;
	memcpy(cc->data, data, len);
	memcpy(cc->data + len, mime, mime_len);

#if defined(HAVE_FORK) && !defined(YUKINO_FOUNDATION) /* hack */
	switch (fork()) {
	case -1:
		/* If fork() failed, just block */
		clipboard_do(cc);
		break;
	case 0:
		clipboard_do(cc);
		exit(0);
	}
#else
	clipboard_do(cc);
#endif

	free(cc);

	return 0;
}

int main(int argc, char *argv[])
{
	SDL_Surface *sur;
	SDL_Window *win;
	SDL_Renderer *ren;
	SDL_Texture *tex;
	SDL_Event ev;
	SDL_Cursor *cur;
	SDL_FRect sel;
	SDL_Rect desk_res;
	/* Mouse down, drag */
	enum { POINTS_DOWN, POINTS_DRAG, POINTS_MAX_ };
	SDL_FPoint points[POINTS_MAX_];
	int down = 0, drag = 0;
	char *file = NULL; /* output file */
	int opt;
	int num_disp;
	static struct option long_opts[] = {
		{"output", required_argument, 0, 'o'},
		/* copy to system clipboard */
		{"copy", no_argument, 0, 'c'},
		{0},
	};
	int esc = 0;
#ifdef YUKINO_LAYER_SHELL
	int layer = 0;
#endif
	int refresh_rate_num, refresh_rate_den;
	Uint64 redraw_ns;
	int copy;
	yukino_rect_t w;
	int show_window = 0;

	copy = 0;

	/* parse command line opts */
	while ((opt = getopt_long(argc, argv, "o:c", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'o':
			/* output file */
			file = strdup(optarg);
			break;
		case 'c': copy = 1; break;
		default:
			fprintf(stderr, "usage: %s [-o output.png]\n", argv[0]);
			return 1;
		}
	}

	if (!init_sdl_video())
		return 1;

	num_disp = get_desktop_res(&desk_res, &refresh_rate_num, &refresh_rate_den);
	if (refresh_rate_num == 0)
		refresh_rate_num = 60;
	if (refresh_rate_den == 0)
		refresh_rate_den = 60;
	redraw_ns = SDL_NS_PER_SECOND * refresh_rate_den / refresh_rate_num;

	{
		yukino_connection_t *conn;

		if (yukino_connect(&conn) < 0)
			return 1; /* oops */

		/* Doesn't matter if locking and unlocking fails..
		 * It's only here in an attempt to maintain state */
		yukino_lock(conn);

		windows_fill(conn);

		sur = sdl_screenshot_display(conn);

		yukino_unlock(conn);

		yukino_disconnect(conn);
	}

	if (!sur)
		return 1;

	{
		SDL_PropertiesID props = SDL_CreateProperties();

		SDL_SetNumberProperty(
			props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, desk_res.h);
		SDL_SetNumberProperty(
			props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, desk_res.w);
		SDL_SetBooleanProperty(
			props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
		SDL_SetBooleanProperty(
			props, SDL_PROP_WINDOW_CREATE_ALWAYS_ON_TOP_BOOLEAN, true);
		SDL_SetBooleanProperty(
			props, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);
		SDL_SetBooleanProperty(
			props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
		SDL_SetNumberProperty(
			props, SDL_PROP_WINDOW_CREATE_X_NUMBER, desk_res.x);
		SDL_SetNumberProperty(
			props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, desk_res.y);
		SDL_SetBooleanProperty(
			props, SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, true);

		/* On MATE, if there is only one display, the top bar will push
		 * the window down. Bypass that by setting the window to
		 * fullscreen.
		 *
		 * We explicitly DON'T do this for multi-display desktops,
		 * because that ends up having the window on only one display,
		 * which is Not What We Want */

		/* err, this makes SDL pop up some weird bullshit on macos,
		 * so don't do it there i guess */
		if (num_disp == 1 && SDL_strcmp(SDL_GetCurrentVideoDriver(), "cocoa")) {
			SDL_SetBooleanProperty(
				props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
		}

#ifdef YUKINO_LAYER_SHELL
		layer = layer_shell_available();
		if (layer)
			SDL_SetBooleanProperty(props,
				SDL_PROP_WINDOW_CREATE_WAYLAND_SURFACE_ROLE_CUSTOM_BOOLEAN,
				true);
#endif

		win = SDL_CreateWindowWithProperties(props);

		SDL_DestroyProperties(props);
	}

	if (!win)
		goto end;

#ifdef YUKINO_LAYER_SHELL
	if (layer && layer_shell_attach(win, desk_res.w, desk_res.h) < 0) {
		layer_shell_detach();
		SDL_DestroyWindow(win);
		goto end;
	}
#endif

	show_window = 1;

	ren = SDL_CreateRenderer(win, NULL);
	if (!ren)
		goto end;
	tex = SDL_CreateTextureFromSurface(ren, sur);

	cur = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR);
	SDL_SetCursor(cur);

	do {
		float mx, my;
		yukino_rect_t w;
		SDL_FRect rendsel;
		float scale_to_render, scale_from_render;
		int redraw = 0;
		static Uint64 next_redraw;
		Uint64 this_redraw;

		{
			int www, hhh;
			SDL_GetRenderOutputSize(ren, &www, &hhh);
			scale_to_render = (float)www / sur->w;
			scale_from_render = (float)sur->w / www;
		}

		if (show_window) redraw = 1;

		switch (ev.type) {
		case SDL_EVENT_WINDOW_SHOWN:
		case SDL_EVENT_WINDOW_EXPOSED: redraw = 1; break;
		case SDL_EVENT_MOUSE_BUTTON_DOWN: down = 1;
#define SCALE_FROM_WINDOW(x, y, px, py) \
	do { \
		SDL_RenderCoordinatesFromWindow(ren, x, y, px, py); \
		*(px) *= scale_from_render; \
		*(py) *= scale_from_render; \
	} while (0)
			SCALE_FROM_WINDOW(ev.button.x, ev.button.y, &points[POINTS_DOWN].x,
				&points[POINTS_DOWN].y);
			redraw = 1;
			break;
		case SDL_EVENT_MOUSE_MOTION:
			if (down)
				drag = 1;
			SCALE_FROM_WINDOW(ev.motion.x, ev.motion.y, &points[POINTS_DRAG].x,
				&points[POINTS_DRAG].y);
			redraw = 1;
			break;
		case SDL_EVENT_KEY_DOWN:
			if (ev.key.key == SDLK_ESCAPE) {
				esc = 1;
				goto out;
			}
			break;
		case SDL_EVENT_MOUSE_BUTTON_UP: goto out;
		}

		if (!redraw)
			continue;

		/* FIXME check the monitor with the highest refresh rate */
		this_redraw = SDL_GetTicksNS();
		if (this_redraw < next_redraw)
			continue;
		next_redraw = this_redraw + redraw_ns;

		/* Adjust selection */
		if (drag) {
			/* Lol wow SDL has a function for this */
			SDL_GetRectEnclosingPointsFloat(points, POINTS_MAX_, NULL, &sel);
		} else {
			SDL_GetMouseState(&mx, &my);

			if (windows_query_at_point(mx, my, &w) == YUKINO_RESULT_OK) {
				pixels_to_points(&sel, &w, 1.0);
				SCALE_FROM_WINDOW(sel.x, sel.y, &sel.x, &sel.y);
				SCALE_FROM_WINDOW(sel.w, sel.h, &sel.w, &sel.h);
			} else {
				/* the "selection" is the whole display */
				sel.x = sel.y = 0;
				sel.w = sur->w;
				sel.h = sur->h;
			}
		}

		fixup(&sel, sur);

		rendsel.x = sel.x * scale_to_render;
		rendsel.y = sel.y * scale_to_render;
		rendsel.w = sel.w * scale_to_render;
		rendsel.h = sel.h * scale_to_render;

		/* now we begin our blitting journey */
		SDL_RenderClear(ren);

		/* Apparently not supported everywhere... we'd need to store a
		 * separate texture thats at half visible if we want to support
		 * those platforms */
		SDL_SetTextureColorMod(tex, 127, 127, 127);
		SDL_RenderTexture(ren, tex, NULL, NULL);

		SDL_SetTextureColorMod(tex, 255, 255, 255);
		SDL_RenderTexture(ren, tex, &sel, &rendsel);

		SDL_RenderPresent(ren);

		if (show_window) {
			SDL_ShowWindow(win);
#ifdef YUKINO_FOUNDATION
			mac_set_window_always_on_top(win);
#endif
			show_window = 0;
		}
	} while (SDL_WaitEvent(&ev));

out:
	/* We're done here, and hopefully we have a selection (right?)
	 * So, take what we have, and shove it into the png writer */

	/* No longer need any of this */
	SDL_DestroyTexture(tex);
	SDL_DestroyRenderer(ren);
#ifdef YUKINO_LAYER_SHELL
	if (layer)
		layer_shell_detach();
#endif
	SDL_DestroyWindow(win);
	SDL_DestroyCursor(cur);

	/* User wants to exit out, so do it */
	if (esc)
		goto end;

	if (!copy && !file) {
		/* Ask the user where to save the damn file */
		volatile struct dialog_cb c;
		c.sem = SDL_CreateSemaphore(0);
		c.file = NULL;

		static const SDL_DialogFileFilter filters[] = {
			{"PNG (Portable Network Graphics)", "png"},
			{"All files",                       "*"  },
		};

		SDL_ShowSaveFileDialog(
			dialog_cb, (void *)&c, NULL, filters, SDL_arraysize(filters), NULL);

		/* Wait until the semaphore is signaled
		 * ...but we still need to handle events */
		while (!SDL_WaitSemaphoreTimeout(c.sem, 10))
			SDL_PumpEvents();

		SDL_DestroySemaphore(c.sem);

		file = c.file;
	}

	SDL_Quit();

	points_to_pixels(&w, &sel,
		1.0); /* This is in render coordinates, but we need integers */

	if (copy) {
		/* */
		SDL_IOStream *io;
		SDL_PropertiesID prop;
		void *data;
		int64_t sz;

		io = SDL_IOFromDynamicMem();

		/* */
		sdl_write_surface_to_png_io(io, sur, &w);

		prop = SDL_GetIOProperties(io);
		data = SDL_GetPointerProperty(
			prop, SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, NULL);
		sz = SDL_GetIOSize(io);
		/* Now, set it back to NULL */
		SDL_SetPointerProperty(
			prop, SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, NULL);

		SDL_CloseIO(io);

		/* Copy! */
		clipboard_copy(data, sz, "image/png");

		/* Save the result also to a file if requested */
		if (file)
			SDL_SaveFile(file, data, sz);

		/* Now this data is owned by the forked process */
		SDL_free(data);
	} else if (file) {
		sdl_write_surface_to_png(file, sur, &w);
	}

	free(file);

end:
	SDL_DestroySurface(sur);
	return 0;
}
