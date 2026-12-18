// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L

/*
 * Minimal Titan 2 boot menu.  No libdrm, external assets, partition changes,
 * or reboot operations are used.  Build with MENU_TEST for host-only tests.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/input.h>

#define MENU_WIDTH 1440
#define MENU_HEIGHT 1440
#define MENU_TIMEOUT_SECONDS 3
#define COUNTDOWN_Y 1240
#define COUNTDOWN_H 100
#define TOUCH_DEVICE_NAME "Synaptics 57695-006"
#define MAX_EVENT_DEVICES 64
#define MAX_CONNECTORS 32
#define MAX_CRTCS 32
#define CONNECTOR_CONNECTED 1u /* UAPI connector.connection value */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define COLOR_BACKGROUND 0x00101828u
#define COLOR_TEXT 0x00f4f7fbu
#define COLOR_MUTED 0x00a8b3c7u
#define COLOR_LINUX 0x00c74b16u
#define COLOR_ANDROID 0x002f7d4fu
#define COLOR_RECOVERY 0x0000788cu
#define COLOR_REBOOT 0x002f7d4fu
#define COLOR_FASTBOOT 0x00806a1eu
#define COLOR_SHELL 0x005a3f9eu
#define COLOR_SPLIT 0x00a3541cu
#define COLOR_POWEROFF 0x00b52b3au
#define COLOR_BACK 0x003d4a61u
#define COLOR_BORDER 0x00e7edf7u

struct rect {
    int x;
    int y;
    int w;
    int h;
};

enum page {
    PAGE_MAIN,
    PAGE_RECOVERY,
    PAGE_SHELL,
    PAGE_CONFIRM_SPLIT,
    PAGE_CONFIRM_ANDROID,
    PAGE_NOTICE
};

enum action {
    ACTION_NONE = 0,
    ACTION_LINUX,
    ACTION_ANDROID,
    ACTION_RECOVERY,
    ACTION_REBOOT,
    ACTION_FASTBOOT,
    ACTION_SHELL,
    ACTION_POWEROFF,
    ACTION_SPLIT,
    ACTION_YES,
    ACTION_BACK
};

/* Process exit selections.  1 is reserved for errors. */
#define EXIT_LINUX 0
#define EXIT_ANDROID 2
#define EXIT_REBOOT 3
#define EXIT_FASTBOOT 4
#define EXIT_SHELL 5
#define EXIT_POWEROFF 6
#define EXIT_SPLIT 7

static const struct rect LINUX_RECT = {180, 430, 1080, 190};
static const struct rect ANDROID_RECT = {180, 670, 1080, 190};
static const struct rect RECOVERY_RECT = {180, 910, 1080, 190};
/* Recovery page: six stacked buttons. */
static const struct rect R_REBOOT_RECT = {180, 320, 1080, 130};
static const struct rect R_FASTBOOT_RECT = {180, 470, 1080, 130};
static const struct rect R_SHELL_RECT = {180, 620, 1080, 130};
static const struct rect R_SPLIT_RECT = {180, 770, 1080, 130};
static const struct rect R_POWEROFF_RECT = {180, 920, 1080, 130};
static const struct rect R_BACK_RECT = {180, 1070, 1080, 130};
/* Split confirmation page. */
static const struct rect YES_RECT = {180, 640, 1080, 190};
static const struct rect BACK_RECT = {180, 900, 1080, 190};
/* Two caller-supplied lines for the button-less notice page. */
static const char *notice_lines[2] = {"", ""};
/* Shell page: shown while the USB rescue shell is running. */
static const struct rect S_REBOOT_RECT = {180, 510, 1080, 190};
static const struct rect S_FASTBOOT_RECT = {180, 740, 1080, 190};
static const struct rect S_POWEROFF_RECT = {180, 970, 1080, 190};

struct canvas {
    uint32_t *pixels;
    uint32_t stride; /* pixels, not bytes */
};

/* 5x7 glyphs, bit 4 is the leftmost pixel.  Digits, A-Z, - / : ? . */
static const uint8_t FONT[][7] = {
    {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}, /* 0 */
    {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}, /* 1 */
    {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}, /* 2 */
    {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e}, /* 3 */
    {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}, /* 4 */
    {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}, /* 5 */
    {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}, /* 6 */
    {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
    {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}, /* 8 */
    {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}, /* 9 */
    {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, /* A */
    {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}, /* B */
    {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}, /* C */
    {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e}, /* D */
    {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}, /* E */
    {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}, /* F */
    {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}, /* G */
    {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, /* H */
    {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}, /* I */
    {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0c}, /* J */
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}, /* L */
    {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
    {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, /* O */
    {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}, /* P */
    {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}, /* Q */
    {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}, /* R */
    {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}, /* S */
    {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, /* U */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}, /* V */
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}, /* W */
    {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}, /* X */
    {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04}, /* Y */
    {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}, /* Z */
    {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00}, /* - */
    {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}, /* / */
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}, /* : */
    {0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}, /* ? */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c}  /* . */
};

static const uint8_t *glyph_for(unsigned char c)
{
    static const uint8_t blank[7];
    if (c == ' ')
        return blank;
    if (c >= 'a' && c <= 'z')
        c = (unsigned char)(c - 'a' + 'A');
    if (c >= '0' && c <= '9')
        return FONT[c - '0'];
    if (c >= 'A' && c <= 'Z')
        return FONT[10 + c - 'A'];
    switch (c) {
    case '-': return FONT[36];
    case '/': return FONT[37];
    case ':': return FONT[38];
    case '.': return FONT[40];
    default:  return FONT[39];
    }
}

static void fill_rect(struct canvas *c, struct rect r, uint32_t color)
{
    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w;
    int y1 = r.y + r.h;
    int x;
    int y;

    if (x1 > MENU_WIDTH)
        x1 = MENU_WIDTH;
    if (y1 > MENU_HEIGHT)
        y1 = MENU_HEIGHT;
    if (r.w <= 0 || r.h <= 0 || x0 >= x1 || y0 >= y1)
        return;

    for (y = y0; y < y1; ++y) {
        uint32_t *row = c->pixels + (size_t)y * c->stride;
        for (x = x0; x < x1; ++x)
            row[x] = color;
    }
}

static size_t text_width(const char *text, int scale)
{
    size_t length = strlen(text);
    if (length == 0)
        return 0;
    return length * (size_t)(6 * scale) - (size_t)scale;
}

static void draw_text(struct canvas *c, int x, int y, const char *text,
                      int scale, uint32_t color)
{
    const unsigned char *p = (const unsigned char *)text;

    for (; *p != '\0'; ++p) {
        const uint8_t *glyph = glyph_for(*p);
        int row;
        int col;

        for (row = 0; row < 7; ++row) {
            for (col = 0; col < 5; ++col) {
                if ((glyph[row] & (uint8_t)(1u << (4 - col))) != 0) {
                    struct rect pixel = {
                        x + col * scale, y + row * scale, scale, scale
                    };
                    fill_rect(c, pixel, color);
                }
            }
        }
        x += 6 * scale;
    }
}

static void draw_centered(struct canvas *c, int y, const char *text,
                          int scale, uint32_t color)
{
    size_t width = text_width(text, scale);
    int x = width < MENU_WIDTH ? (MENU_WIDTH - (int)width) / 2 : 0;
    draw_text(c, x, y, text, scale, color);
}

static void draw_button(struct canvas *c, const struct rect *r,
                        const char *label, uint32_t color)
{
    const int scale = 12;
    struct rect inner = {r->x + 6, r->y + 6, r->w - 12, r->h - 12};
    int label_y = r->y + (r->h - 7 * scale) / 2;

    fill_rect(c, *r, COLOR_BORDER);
    fill_rect(c, inner, color);
    draw_centered(c, label_y, label, scale, COLOR_TEXT);
}

static void render_countdown(struct canvas *c, const char *text)
{
    struct rect strip = {0, COUNTDOWN_Y, MENU_WIDTH, COUNTDOWN_H};
    fill_rect(c, strip, COLOR_BACKGROUND);
    draw_centered(c, 1260, text, 6, COLOR_MUTED);
}

static void render_menu(struct canvas *c, enum page page, int seconds_left)
{
    char countdown[64];
    struct rect all = {0, 0, MENU_WIDTH, MENU_HEIGHT};

    fill_rect(c, all, COLOR_BACKGROUND);
    draw_centered(c, 145, "TITAN 2", 16, COLOR_TEXT);

    if (page == PAGE_MAIN) {
        draw_centered(c, 300, "SELECT BOOT MODE", 6, COLOR_MUTED);
        draw_button(c, &LINUX_RECT, "LINUX", COLOR_LINUX);
        draw_button(c, &ANDROID_RECT, "ANDROID", COLOR_ANDROID);
        draw_button(c, &RECOVERY_RECT, "RECOVERY", COLOR_RECOVERY);
        (void)snprintf(countdown, sizeof(countdown),
                       "LINUX STARTS IN %d S", seconds_left);
        draw_centered(c, 1260, countdown, 6, COLOR_MUTED);
    } else if (page == PAGE_RECOVERY) {
        draw_centered(c, 270, "RECOVERY", 5, COLOR_MUTED);
        draw_button(c, &R_REBOOT_RECT, "REBOOT", COLOR_REBOOT);
        draw_button(c, &R_FASTBOOT_RECT, "FASTBOOT", COLOR_FASTBOOT);
        draw_button(c, &R_SHELL_RECT, "USB SHELL", COLOR_SHELL);
        draw_button(c, &R_SPLIT_RECT, "SPLIT DISK", COLOR_SPLIT);
        draw_button(c, &R_POWEROFF_RECT, "POWER OFF", COLOR_POWEROFF);
        draw_button(c, &R_BACK_RECT, "BACK", COLOR_BACK);
        draw_centered(c, 1260, "NO TIMEOUT", 6, COLOR_MUTED);
    } else if (page == PAGE_CONFIRM_SPLIT) {
        draw_centered(c, 285, "SPLIT THE DISK", 10, COLOR_TEXT);
        draw_centered(c, 400, "LINUX 300 GB - ANDROID 166 GB", 5, COLOR_MUTED);
        draw_centered(c, 470, "LINUX FILES STAY. THIS CANNOT BE UNDONE.", 5, COLOR_MUTED);
        draw_centered(c, 540, "TAKES SOME MINUTES. KEEP THE POWER ON.", 5, COLOR_MUTED);
        draw_button(c, &YES_RECT, "YES", COLOR_POWEROFF);
        draw_button(c, &BACK_RECT, "BACK", COLOR_BACK);
        draw_centered(c, 1260, "NO TIMEOUT", 6, COLOR_MUTED);
    } else if (page == PAGE_CONFIRM_ANDROID) {
        draw_centered(c, 285, "START ANDROID", 10, COLOR_TEXT);
        draw_centered(c, 400, "ANDROID STARTS ONCE.", 5, COLOR_MUTED);
        draw_centered(c, 470, "THE NEXT POWER ON OR RESTART", 5, COLOR_MUTED);
        draw_centered(c, 540, "RETURNS TO THIS MENU.", 5, COLOR_MUTED);
        draw_button(c, &YES_RECT, "YES", COLOR_ANDROID);
        draw_button(c, &BACK_RECT, "BACK", COLOR_BACK);
        draw_centered(c, 1260, "NO TIMEOUT", 6, COLOR_MUTED);
    } else if (page == PAGE_NOTICE) {
        draw_centered(c, 560, notice_lines[0], 9, COLOR_TEXT);
        draw_centered(c, 720, notice_lines[1], 6, COLOR_MUTED);
    } else {
        draw_centered(c, 285, "USB SHELL ACTIVE", 10, COLOR_TEXT);
        draw_centered(c, 400, "CONNECT THE USB SERIAL PORT", 5, COLOR_MUTED);
        draw_button(c, &S_REBOOT_RECT, "REBOOT", COLOR_REBOOT);
        draw_button(c, &S_FASTBOOT_RECT, "FASTBOOT", COLOR_FASTBOOT);
        draw_button(c, &S_POWEROFF_RECT, "POWER OFF", COLOR_POWEROFF);
        draw_centered(c, 1260, "LINUX WILL NOT START", 6, COLOR_MUTED);
    }
}

static bool rect_contains(const struct rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w &&
           y >= r->y && y < r->y + r->h;
}

static enum action hit_test(enum page page, int x, int y)
{
    if (page == PAGE_MAIN) {
        if (rect_contains(&LINUX_RECT, x, y))
            return ACTION_LINUX;
        if (rect_contains(&ANDROID_RECT, x, y))
            return ACTION_ANDROID;
        if (rect_contains(&RECOVERY_RECT, x, y))
            return ACTION_RECOVERY;
    } else if (page == PAGE_RECOVERY) {
        if (rect_contains(&R_REBOOT_RECT, x, y))
            return ACTION_REBOOT;
        if (rect_contains(&R_FASTBOOT_RECT, x, y))
            return ACTION_FASTBOOT;
        if (rect_contains(&R_SHELL_RECT, x, y))
            return ACTION_SHELL;
        if (rect_contains(&R_SPLIT_RECT, x, y))
            return ACTION_SPLIT;
        if (rect_contains(&R_POWEROFF_RECT, x, y))
            return ACTION_POWEROFF;
        if (rect_contains(&R_BACK_RECT, x, y))
            return ACTION_BACK;
    } else if (page == PAGE_CONFIRM_SPLIT || page == PAGE_CONFIRM_ANDROID) {
        if (rect_contains(&YES_RECT, x, y))
            return ACTION_YES;
        if (rect_contains(&BACK_RECT, x, y))
            return ACTION_BACK;
    } else if (page == PAGE_NOTICE) {
        return ACTION_NONE;
    } else {
        if (rect_contains(&S_REBOOT_RECT, x, y))
            return ACTION_REBOOT;
        if (rect_contains(&S_FASTBOOT_RECT, x, y))
            return ACTION_FASTBOOT;
        if (rect_contains(&S_POWEROFF_RECT, x, y))
            return ACTION_POWEROFF;
    }
    return ACTION_NONE;
}

struct touch_state {
    int32_t min_x;
    int32_t max_x;
    int32_t min_y;
    int32_t max_y;
    int x;
    int y;
    bool down;
    enum action pressed;
};

static int map_axis(int32_t value, int32_t minimum, int32_t maximum)
{
    int64_t numerator;
    int64_t range;

    if (value <= minimum)
        return 0;
    if (value >= maximum)
        return MENU_WIDTH - 1;
    range = (int64_t)maximum - minimum;
    numerator = ((int64_t)value - minimum) * (MENU_WIDTH - 1);
    return (int)(numerator / range);
}

static int touch_state_init(struct touch_state *state,
                            int32_t min_x, int32_t max_x, int32_t value_x,
                            int32_t min_y, int32_t max_y, int32_t value_y)
{
    if (max_x <= min_x || max_y <= min_y)
        return -1;
    memset(state, 0, sizeof(*state));
    state->min_x = min_x;
    state->max_x = max_x;
    state->min_y = min_y;
    state->max_y = max_y;
    state->x = map_axis(value_x, min_x, max_x);
    state->y = map_axis(value_y, min_y, max_y);
    return 0;
}

/* Returns an action only for a release inside the button where press began. */
static enum action touch_event(struct touch_state *state, enum page page,
                               const struct input_event *event)
{
    if (event->type == EV_ABS) {
        if (event->code == ABS_MT_POSITION_X) {
            state->x = map_axis(event->value, state->min_x, state->max_x);
        } else if (event->code == ABS_MT_POSITION_Y) {
            state->y = map_axis(event->value, state->min_y, state->max_y);
        }
        return ACTION_NONE;
    }

    if (event->type == EV_SYN && event->code == SYN_DROPPED) {
        state->down = false;
        state->pressed = ACTION_NONE;
        return ACTION_NONE;
    }

    if (event->type != EV_KEY || event->code != BTN_TOUCH)
        return ACTION_NONE;

    if (event->value == 1 && !state->down) {
        state->down = true;
        state->pressed = hit_test(page, state->x, state->y);
    } else if (event->value == 0 && state->down) {
        enum action released = hit_test(page, state->x, state->y);
        enum action result = ACTION_NONE;

        if (state->pressed != ACTION_NONE && state->pressed == released)
            result = released;
        state->down = false;
        state->pressed = ACTION_NONE;
        return result;
    }
    return ACTION_NONE;
}

/* -1 means keep running; EXIT_* values are final process exit selections. */
static int reduce_action(enum page *page, enum action action)
{
    if (*page == PAGE_MAIN) {
        if (action == ACTION_LINUX)
            return EXIT_LINUX;
        if (action == ACTION_RECOVERY) {
            *page = PAGE_RECOVERY;
            return -1;
        }
        if (action == ACTION_ANDROID)
            *page = PAGE_CONFIRM_ANDROID;
        return -1;
    }
    if (*page == PAGE_CONFIRM_ANDROID) {
        if (action == ACTION_YES)
            return EXIT_ANDROID;
        if (action == ACTION_BACK)
            *page = PAGE_MAIN;
        return -1;
    }
    if (*page == PAGE_NOTICE)
        return -1;
    if (*page == PAGE_CONFIRM_SPLIT) {
        if (action == ACTION_YES)
            return EXIT_SPLIT;
        if (action == ACTION_BACK)
            *page = PAGE_RECOVERY;
        return -1;
    }
    if (action == ACTION_REBOOT)
        return EXIT_REBOOT;
    if (action == ACTION_FASTBOOT)
        return EXIT_FASTBOOT;
    if (action == ACTION_POWEROFF)
        return EXIT_POWEROFF;
    if (*page == PAGE_RECOVERY) {
        if (action == ACTION_SHELL)
            return EXIT_SHELL;
        if (action == ACTION_SPLIT) {
            *page = PAGE_CONFIRM_SPLIT;
            return -1;
        }
        if (action == ACTION_BACK) {
            *page = PAGE_MAIN;
            return -1;
        }
    }
    return -1;
}

/* Only the main page counts down; recovery and shell pages wait forever. */
static bool page_is_timed(enum page page)
{
    return page == PAGE_MAIN;
}

#ifndef MENU_TEST

static volatile sig_atomic_t stop_requested;

static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int retry_ioctl(int fd, unsigned long request, void *argument)
{
    int result;
    do {
        result = ioctl(fd, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int find_active_connector(int fd, uint32_t *connector_id,
                                 struct drm_mode_crtc *saved, int *restore_valid)
{
    struct drm_mode_card_res resources;
    uint32_t connectors[MAX_CONNECTORS];
    uint32_t crtcs[MAX_CRTCS];
    uint32_t count, crtc_count;
    uint32_t i;

    memset(&resources, 0, sizeof(resources));
    if (retry_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) < 0) {
        perror("DRM_IOCTL_MODE_GETRESOURCES");
        return -1;
    }
    if (resources.count_connectors == 0 ||
        resources.count_connectors > MAX_CONNECTORS ||
        resources.count_crtcs == 0 || resources.count_crtcs > MAX_CRTCS) {
        fprintf(stderr, "Unsupported connector/CRTC count: %u/%u\n",
                resources.count_connectors, resources.count_crtcs);
        return -1;
    }

    count = resources.count_connectors;
    crtc_count = resources.count_crtcs;
    memset(connectors, 0, sizeof(connectors));
    memset(crtcs, 0, sizeof(crtcs));
    memset(&resources, 0, sizeof(resources));
    resources.connector_id_ptr = (uintptr_t)connectors;
    resources.crtc_id_ptr = (uintptr_t)crtcs;
    resources.count_connectors = count;
    resources.count_crtcs = crtc_count;
    if (retry_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &resources) < 0) {
        perror("DRM_IOCTL_MODE_GETRESOURCES (IDs)");
        return -1;
    }
    if (resources.count_connectors > count || resources.count_crtcs > crtc_count) {
        fprintf(stderr, "Connector/CRTC list changed during discovery\n");
        return -1;
    }

    *restore_valid = 0;
    for (i = 0; i < resources.count_connectors; ++i) {
        struct drm_mode_get_connector connector;
        struct drm_mode_get_encoder encoder;
        struct drm_mode_crtc crtc;
        struct drm_mode_modeinfo modes[64];
        uint32_t mode_count;

        memset(&connector, 0, sizeof(connector));
        connector.connector_id = connectors[i];
        if (retry_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) < 0)
            continue;
        if (connector.connection != CONNECTOR_CONNECTED)
            continue;

        memset(&encoder, 0, sizeof(encoder));
        if (connector.encoder_id != 0) {
            encoder.encoder_id = connector.encoder_id;
            if (retry_ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &encoder) < 0) {
                perror("DRM_IOCTL_MODE_GETENCODER");
                return -1;
            }
        }

        memset(&crtc, 0, sizeof(crtc));
        crtc.crtc_id = encoder.crtc_id;
        if (encoder.crtc_id != 0 &&
            retry_ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) == 0 &&
            crtc.mode_valid != 0) {
            if (crtc.mode.hdisplay == MENU_WIDTH && crtc.mode.vdisplay == MENU_HEIGHT) {
                *saved = crtc;
                *restore_valid = crtc.fb_id != 0;
                *connector_id = connectors[i];
                return 0;
            }
        }

        /* Lomiri may already have released its CRTC. Use the panel's preferred mode. */
        mode_count = connector.count_modes;
        if (mode_count == 0 || mode_count > 64)
            continue;
        memset(modes, 0, sizeof(modes));
        memset(&connector, 0, sizeof(connector));
        connector.connector_id = connectors[i];
        connector.count_modes = mode_count;
        connector.modes_ptr = (uintptr_t)modes;
        if (retry_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector) < 0)
            continue;
        for (uint32_t j = 0; j < connector.count_modes && j < 64; ++j) {
            if (modes[j].hdisplay != MENU_WIDTH || modes[j].vdisplay != MENU_HEIGHT)
                continue;
            memset(saved, 0, sizeof(*saved));
            saved->crtc_id = encoder.crtc_id != 0 ? encoder.crtc_id : crtcs[0];
            saved->mode = modes[j];
            saved->mode_valid = 1;
            *connector_id = connectors[i];
            return 0;
        }
    }

    fprintf(stderr, "No connected connector with a 1440x1440 mode\n");
    return -1;
}

static int open_touch(struct touch_state *state)
{
    unsigned int index;

    for (index = 0; index < MAX_EVENT_DEVICES; ++index) {
        char path[64];
        char name[128];
        struct input_absinfo x_info;
        struct input_absinfo y_info;
        int fd;

        (void)snprintf(path, sizeof(path), "/dev/input/event%u", index);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;

        memset(name, 0, sizeof(name));
        if (retry_ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0 ||
            strcmp(name, TOUCH_DEVICE_NAME) != 0) {
            (void)close(fd);
            continue;
        }

        memset(&x_info, 0, sizeof(x_info));
        memset(&y_info, 0, sizeof(y_info));
        if (retry_ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &x_info) < 0 ||
            retry_ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &y_info) < 0) {
            perror("EVIOCGABS on matched touch device");
            (void)close(fd);
            return -1;
        }
        if (touch_state_init(state,
                             x_info.minimum, x_info.maximum, x_info.value,
                             y_info.minimum, y_info.maximum, y_info.value) < 0) {
            fprintf(stderr, "Invalid ABS_MT_POSITION range on %s\n", path);
            (void)close(fd);
            return -1;
        }
        return fd;
    }

    fprintf(stderr, "Touch device not found: %s\n", TOUCH_DEVICE_NAME);
    return -1;
}

static int64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (int64_t)now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
}

struct app {
    int drm_fd;
    int touch_fd;
    int master;
    int crtc_active;
    int restore_valid;
    uint32_t connector_id;
    uint32_t fb_id;
    struct drm_mode_crtc saved;
    struct drm_mode_crtc shown; /* the menu's own CRTC setting, for presenting again */
    struct drm_mode_create_dumb dumb;
    void *mapping;
    size_t mapping_size;
};

/*
 * The panel is in command mode: the driver sends one frame per commit and
 * nothing when the buffer merely changes.  Every redraw must therefore be
 * presented.  DIRTYFB is the cheap commit; setting the CRTC again is the fallback.
 */
/*
 * Drawing happens in ordinary memory.  The scanout buffer is device memory where
 * single pixel stores are slow (a full redraw took seconds), so a finished frame
 * is copied there row by row.
 */
static uint32_t shadow[MENU_WIDTH * MENU_HEIGHT];

static int present_rows(struct app *app, int y0, int y1)
{
    struct drm_mode_fb_dirty_cmd dirty;
    struct drm_mode_crtc again;
    uint8_t *target = (uint8_t *)app->mapping;
    int row;

    if (y0 < 0)
        y0 = 0;
    if (y1 > MENU_HEIGHT)
        y1 = MENU_HEIGHT;
    for (row = y0; row < y1; ++row)
        memcpy(target + (size_t)row * app->dumb.pitch,
               shadow + (size_t)row * MENU_WIDTH,
               (size_t)MENU_WIDTH * sizeof(shadow[0]));
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = app->fb_id;
    if (retry_ioctl(app->drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0)
        return 0;
    again = app->shown;
    again.set_connectors_ptr = (uintptr_t)&app->connector_id;
    again.count_connectors = 1;
    if (retry_ioctl(app->drm_fd, DRM_IOCTL_MODE_SETCRTC, &again) == 0)
        return 0;
    perror("present frame");
    return -1;
}

static int present(struct app *app)
{
    return present_rows(app, 0, MENU_HEIGHT);
}

static void show_starting_linux(struct app *app, struct canvas *canvas)
{
    render_countdown(canvas, "STARTING LINUX...");
    (void)present_rows(app, COUNTDOWN_Y, COUNTDOWN_Y + COUNTDOWN_H);
}

static int run_loop(struct app *app, struct canvas *canvas,
                    struct touch_state *touch, enum page page)
{
    const int64_t one_second = INT64_C(1000000000);
    int64_t start = monotonic_ns();
    int64_t deadline;
    int last_seconds = -1;
    bool full_redraw = true;

    if (start < 0) {
        perror("clock_gettime");
        return -1;
    }
    deadline = start + MENU_TIMEOUT_SECONDS * one_second;

    for (;;) {
        struct pollfd pfd;
        struct input_event events[32];
        int64_t now = monotonic_ns();
        int64_t remaining;
        int seconds;
        int timeout_ms;
        int polled;
        ssize_t bytes;
        size_t i;

        if (now < 0) {
            perror("clock_gettime");
            return -1;
        }
        if (stop_requested) {
            fprintf(stderr, "Interrupted\n");
            return -1;
        }
        if (!page_is_timed(page))
            deadline = now + one_second; /* never expires on these pages */
        if (now >= deadline) {
            show_starting_linux(app, canvas);
            return EXIT_LINUX;
        }

        remaining = deadline - now;
        seconds = page_is_timed(page) ?
                  (int)((remaining + one_second - 1) / one_second) : 0;
        if (full_redraw) {
            render_menu(canvas, page, seconds);
            if (present(app) < 0)
                return -1;
            full_redraw = false;
            last_seconds = seconds;
        } else if (seconds != last_seconds) {
            char countdown[64];
            (void)snprintf(countdown, sizeof(countdown),
                           "LINUX STARTS IN %d S", seconds);
            render_countdown(canvas, countdown);
            if (present_rows(app, COUNTDOWN_Y, COUNTDOWN_Y + COUNTDOWN_H) < 0)
                return -1;
            last_seconds = seconds;
        }

        timeout_ms = (int)((remaining + INT64_C(999999)) / INT64_C(1000000));
        if (timeout_ms > 1000)
            timeout_ms = 1000;
        if (timeout_ms < 1)
            timeout_ms = 1;

        pfd.fd = app->touch_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        polled = poll(&pfd, 1, timeout_ms);
        if (polled < 0) {
            if (errno == EINTR)
                continue;
            perror("poll touch device");
            return -1;
        }
        if (polled == 0)
            continue;
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            fprintf(stderr, "Touch device poll failure\n");
            return -1;
        }
        if ((pfd.revents & POLLIN) == 0)
            continue;

        bytes = read(app->touch_fd, events, sizeof(events));
        if (bytes < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            perror("read touch device");
            return -1;
        }
        if (bytes == 0) {
            fprintf(stderr, "Touch device reached EOF\n");
            return -1;
        }

        for (i = 0; i < (size_t)bytes / sizeof(events[0]); ++i) {
            enum action action = touch_event(touch, page, &events[i]);
            enum page before = page;
            int selection;

            if (action == ACTION_NONE)
                continue;
            selection = reduce_action(&page, action);
            if (selection >= 0) {
                if (selection == EXIT_LINUX)
                    show_starting_linux(app, canvas);
                return selection;
            }
            if (page != before && page_is_timed(page)) {
                now = monotonic_ns();
                if (now < 0) {
                    perror("clock_gettime");
                    return -1;
                }
                deadline = now + MENU_TIMEOUT_SECONDS * one_second;
            }
            full_redraw = true; /* redraw full page after navigation */
            last_seconds = -1;
        }
    }
}

static int cleanup_app(struct app *app, int result)
{
    if (app->crtc_active && app->restore_valid) {
        struct drm_mode_crtc restore = app->saved;
        restore.set_connectors_ptr = (uintptr_t)&app->connector_id;
        restore.count_connectors = 1;
        if (retry_ioctl(app->drm_fd, DRM_IOCTL_MODE_SETCRTC, &restore) < 0) {
            perror("Restore DRM_IOCTL_MODE_SETCRTC");
            result = 1;
        }
    }
    if (app->mapping != MAP_FAILED) {
        if (munmap(app->mapping, app->mapping_size) < 0) {
            perror("munmap dumb buffer");
            result = 1;
        }
    }
    if (app->fb_id != 0) {
        if (retry_ioctl(app->drm_fd, DRM_IOCTL_MODE_RMFB, &app->fb_id) < 0) {
            perror("DRM_IOCTL_MODE_RMFB");
            result = 1;
        }
    }
    if (app->dumb.handle != 0) {
        struct drm_mode_destroy_dumb destroy;
        memset(&destroy, 0, sizeof(destroy));
        destroy.handle = app->dumb.handle;
        if (retry_ioctl(app->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) < 0) {
            perror("DRM_IOCTL_MODE_DESTROY_DUMB");
            result = 1;
        }
    }
    if (app->master) {
        if (retry_ioctl(app->drm_fd, DRM_IOCTL_DROP_MASTER, NULL) < 0) {
            perror("DRM_IOCTL_DROP_MASTER");
            result = 1;
        }
    }
    if (app->touch_fd >= 0)
        (void)close(app->touch_fd);
    if (app->drm_fd >= 0)
        (void)close(app->drm_fd);
    return result;
}

int main(int argc, char **argv)
{
    enum page first_page = PAGE_MAIN;
    struct app app;
    struct sigaction action;
    struct drm_mode_fb_cmd fb;
    struct drm_mode_map_dumb map;
    struct drm_mode_crtc set;
    struct touch_state touch;
    struct canvas canvas;
    int result = 1;

    if (argc == 2 && strcmp(argv[1], "shell") == 0) {
        first_page = PAGE_SHELL;
    } else if (argc == 4 && strcmp(argv[1], "notice") == 0) {
        first_page = PAGE_NOTICE;
        notice_lines[0] = argv[2];
        notice_lines[1] = argv[3];
    } else if (argc != 1) {
        fprintf(stderr, "usage: menu-display [shell | notice LINE1 LINE2]\n");
        return 1;
    }

    memset(&app, 0, sizeof(app));
    app.drm_fd = -1;
    app.touch_fd = -1;
    app.mapping = MAP_FAILED;

    memset(&action, 0, sizeof(action));
    action.sa_handler = request_stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction");
        return 1;
    }

    app.drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (app.drm_fd < 0) {
        perror("open /dev/dri/card0");
        goto out;
    }
    if (retry_ioctl(app.drm_fd, DRM_IOCTL_SET_MASTER, NULL) < 0) {
        perror("DRM_IOCTL_SET_MASTER");
        goto out;
    }
    app.master = 1;

    if (find_active_connector(app.drm_fd, &app.connector_id, &app.saved,
                              &app.restore_valid) < 0)
        goto out;
    if (app.saved.mode.hdisplay != MENU_WIDTH ||
        app.saved.mode.vdisplay != MENU_HEIGHT) {
        fprintf(stderr, "Expected active 1440x1440 mode, got %ux%u\n",
                app.saved.mode.hdisplay, app.saved.mode.vdisplay);
        goto out;
    }

    app.touch_fd = open_touch(&touch);
    if (app.touch_fd < 0)
        goto out;

    memset(&app.dumb, 0, sizeof(app.dumb));
    app.dumb.width = MENU_WIDTH;
    app.dumb.height = MENU_HEIGHT;
    app.dumb.bpp = 32;
    if (retry_ioctl(app.drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &app.dumb) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        goto out;
    }
    if (app.dumb.pitch < MENU_WIDTH * 4 ||
        app.dumb.size < (uint64_t)app.dumb.pitch * MENU_HEIGHT ||
        app.dumb.size > SIZE_MAX) {
        fprintf(stderr, "Invalid dumb-buffer geometry\n");
        goto out;
    }

    memset(&fb, 0, sizeof(fb));
    fb.width = MENU_WIDTH;
    fb.height = MENU_HEIGHT;
    fb.pitch = app.dumb.pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = app.dumb.handle;
    if (retry_ioctl(app.drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
        perror("DRM_IOCTL_MODE_ADDFB");
        goto out;
    }
    app.fb_id = fb.fb_id;

    memset(&map, 0, sizeof(map));
    map.handle = app.dumb.handle;
    if (retry_ioctl(app.drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        goto out;
    }
    if ((off_t)map.offset < 0 || (uint64_t)(off_t)map.offset != map.offset) {
        fprintf(stderr, "Dumb-buffer mmap offset does not fit off_t\n");
        goto out;
    }
    app.mapping_size = (size_t)app.dumb.size;
    app.mapping = mmap(NULL, app.mapping_size, PROT_READ | PROT_WRITE,
                       MAP_SHARED, app.drm_fd, (off_t)map.offset);
    if (app.mapping == MAP_FAILED) {
        perror("mmap dumb buffer");
        goto out;
    }

    memset(&set, 0, sizeof(set));
    set.crtc_id = app.saved.crtc_id;
    set.fb_id = app.fb_id;
    set.x = 0;
    set.y = 0;
    set.set_connectors_ptr = (uintptr_t)&app.connector_id;
    set.count_connectors = 1;
    set.mode_valid = 1;
    set.mode = app.saved.mode;
    if (retry_ioctl(app.drm_fd, DRM_IOCTL_MODE_SETCRTC, &set) < 0) {
        perror("DRM_IOCTL_MODE_SETCRTC");
        goto out;
    }
    app.crtc_active = 1;
    app.shown = set;

    canvas.pixels = shadow;
    canvas.stride = MENU_WIDTH;
    result = run_loop(&app, &canvas, &touch, first_page);
    if (result < 0)
        result = 1;

out:
    return cleanup_app(&app, result);
}

#else /* MENU_TEST */

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        return -1; \
    } \
} while (0)

static int test_layout(void)
{
    const struct rect *rects[] = {
        &LINUX_RECT, &ANDROID_RECT, &RECOVERY_RECT, &R_REBOOT_RECT, &R_FASTBOOT_RECT,
        &R_SHELL_RECT, &R_SPLIT_RECT, &R_POWEROFF_RECT, &R_BACK_RECT,
        &S_REBOOT_RECT, &S_FASTBOOT_RECT, &S_POWEROFF_RECT, &YES_RECT,
        &BACK_RECT
    };
    const struct rect *recovery[] = {
        &R_REBOOT_RECT, &R_FASTBOOT_RECT, &R_SHELL_RECT, &R_SPLIT_RECT,
        &R_POWEROFF_RECT, &R_BACK_RECT
    };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(rects); ++i) {
        CHECK(rects[i]->x >= 0 && rects[i]->y >= 0);
        CHECK(rects[i]->w > 0 && rects[i]->h > 0);
        CHECK(rects[i]->x + rects[i]->w <= MENU_WIDTH);
        CHECK(rects[i]->y + rects[i]->h <= MENU_HEIGHT);
    }
    for (i = 1; i < ARRAY_SIZE(recovery); ++i)
        CHECK(recovery[i - 1]->y + recovery[i - 1]->h < recovery[i]->y);
    CHECK(!rect_contains(&LINUX_RECT, LINUX_RECT.x - 1, LINUX_RECT.y));
    CHECK(rect_contains(&LINUX_RECT, LINUX_RECT.x, LINUX_RECT.y));
    CHECK(!rect_contains(&LINUX_RECT, LINUX_RECT.x + LINUX_RECT.w,
                         LINUX_RECT.y));
    CHECK(hit_test(PAGE_MAIN, 720, 520) == ACTION_LINUX);
    CHECK(hit_test(PAGE_MAIN, 720, 760) == ACTION_ANDROID);
    CHECK(hit_test(PAGE_MAIN, 720, 1000) == ACTION_RECOVERY);
    CHECK(hit_test(PAGE_MAIN, 720, 640) == ACTION_NONE);
    CHECK(hit_test(PAGE_CONFIRM_ANDROID, 720, 700) == ACTION_YES);
    CHECK(hit_test(PAGE_CONFIRM_ANDROID, 720, 990) == ACTION_BACK);
    CHECK(hit_test(PAGE_MAIN, 0, 0) == ACTION_NONE);
    CHECK(hit_test(PAGE_RECOVERY, 720, 380) == ACTION_REBOOT);
    CHECK(hit_test(PAGE_RECOVERY, 720, 530) == ACTION_FASTBOOT);
    CHECK(hit_test(PAGE_RECOVERY, 720, 680) == ACTION_SHELL);
    CHECK(hit_test(PAGE_RECOVERY, 720, 830) == ACTION_SPLIT);
    CHECK(hit_test(PAGE_RECOVERY, 720, 980) == ACTION_POWEROFF);
    CHECK(hit_test(PAGE_RECOVERY, 720, 1130) == ACTION_BACK);
    CHECK(hit_test(PAGE_RECOVERY, 720, 460) == ACTION_NONE);
    CHECK(hit_test(PAGE_CONFIRM_SPLIT, 720, 700) == ACTION_YES);
    CHECK(hit_test(PAGE_CONFIRM_SPLIT, 720, 990) == ACTION_BACK);
    CHECK(hit_test(PAGE_CONFIRM_SPLIT, 720, 860) == ACTION_NONE);
    CHECK(hit_test(PAGE_NOTICE, 720, 700) == ACTION_NONE);
    CHECK(text_width("LINUX FILES STAY. THIS CANNOT BE UNDONE.", 5) < MENU_WIDTH);
    CHECK(text_width("SPLIT DISK", 12) < (size_t)R_SPLIT_RECT.w);
    CHECK(hit_test(PAGE_SHELL, 720, 600) == ACTION_REBOOT);
    CHECK(hit_test(PAGE_SHELL, 720, 830) == ACTION_FASTBOOT);
    CHECK(hit_test(PAGE_SHELL, 720, 1060) == ACTION_POWEROFF);
    CHECK(hit_test(PAGE_SHELL, 720, 720) == ACTION_NONE);
    CHECK(text_width("LINUX", 12) == 348);
    CHECK(text_width("POWER OFF", 12) < (size_t)R_POWEROFF_RECT.w);
    CHECK(text_width("CONNECT THE USB SERIAL PORT", 5) < MENU_WIDTH);
    CHECK(text_width("STARTING LINUX...", 6) < MENU_WIDTH);
    CHECK(MENU_TIMEOUT_SECONDS == 3);
    return 0;
}

static struct input_event input_event(uint16_t type, uint16_t code, int32_t value)
{
    struct input_event event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.code = code;
    event.value = value;
    return event;
}

static enum action tap(struct touch_state *state, enum page page,
                       int32_t raw_x, int32_t raw_y)
{
    struct input_event event;
    enum action action;

    event = input_event(EV_ABS, ABS_MT_POSITION_X, raw_x);
    CHECK(touch_event(state, page, &event) == ACTION_NONE);
    event = input_event(EV_ABS, ABS_MT_POSITION_Y, raw_y);
    CHECK(touch_event(state, page, &event) == ACTION_NONE);
    event = input_event(EV_KEY, BTN_TOUCH, 1);
    CHECK(touch_event(state, page, &event) == ACTION_NONE);
    event = input_event(EV_KEY, BTN_TOUCH, 0);
    action = touch_event(state, page, &event);
    return action;
}

static int test_touch_and_state_machine(void)
{
    struct touch_state state;
    struct input_event event;
    enum page page;
    int32_t ubuntu_raw_x;
    int32_t ubuntu_raw_y;
    int32_t recovery_raw_y;
    int32_t shell_raw_y;

    CHECK(touch_state_init(&state, 100, 4100, 100,
                           200, 4200, 200) == 0);
    CHECK(state.x == 0 && state.y == 0 && !state.down);

    event = input_event(EV_ABS, ABS_MT_POSITION_X, 4100);
    (void)touch_event(&state, PAGE_MAIN, &event);
    CHECK(state.x == 1439);
    event = input_event(EV_ABS, ABS_MT_POSITION_X, 99);
    (void)touch_event(&state, PAGE_MAIN, &event);
    CHECK(state.x == 0);
    event = input_event(EV_ABS, ABS_MT_POSITION_Y, 4200);
    (void)touch_event(&state, PAGE_MAIN, &event);
    CHECK(state.y == 1439);
    event = input_event(EV_ABS, ABS_MT_POSITION_Y, 199);
    (void)touch_event(&state, PAGE_MAIN, &event);
    CHECK(state.y == 0);
    CHECK(touch_state_init(&state, 0, 0, 0, 0, 1, 0) < 0);

    CHECK(touch_state_init(&state, 0, 1439, 720, 0, 1439, 525) == 0);
    page = PAGE_MAIN;
    CHECK(tap(&state, page, 720, 525) == ACTION_LINUX);
    CHECK(reduce_action(&page, ACTION_LINUX) == EXIT_LINUX);

    /* Android needs its button and then YES; BACK returns to the timed page. */
    CHECK(tap(&state, page, 720, 765) == ACTION_ANDROID);
    CHECK(reduce_action(&page, ACTION_ANDROID) == -1);
    CHECK(page == PAGE_CONFIRM_ANDROID);
    CHECK(!page_is_timed(page));
    CHECK(reduce_action(&page, ACTION_LINUX) == -1);
    CHECK(reduce_action(&page, ACTION_REBOOT) == -1);
    CHECK(tap(&state, page, 720, 990) == ACTION_BACK);
    CHECK(reduce_action(&page, ACTION_BACK) == -1);
    CHECK(page == PAGE_MAIN);
    CHECK(reduce_action(&page, ACTION_YES) == -1);
    CHECK(reduce_action(&page, ACTION_ANDROID) == -1);
    CHECK(tap(&state, page, 720, 700) == ACTION_YES);
    CHECK(reduce_action(&page, ACTION_YES) == EXIT_ANDROID);
    page = PAGE_MAIN;

    CHECK(tap(&state, page, 720, 1005) == ACTION_RECOVERY);
    CHECK(reduce_action(&page, ACTION_RECOVERY) == -1);
    CHECK(page == PAGE_RECOVERY);
    CHECK(!page_is_timed(page));
    CHECK(tap(&state, page, 720, 1120) == ACTION_BACK);
    CHECK(reduce_action(&page, ACTION_BACK) == -1);
    CHECK(page == PAGE_MAIN);
    CHECK(page_is_timed(page));

    /* Main page can only start Linux or open recovery. */
    CHECK(reduce_action(&page, ACTION_REBOOT) == -1);
    CHECK(reduce_action(&page, ACTION_FASTBOOT) == -1);
    CHECK(reduce_action(&page, ACTION_SHELL) == -1);
    CHECK(reduce_action(&page, ACTION_POWEROFF) == -1);
    CHECK(page == PAGE_MAIN);

    page = PAGE_RECOVERY;
    CHECK(tap(&state, page, 720, 380) == ACTION_REBOOT);
    CHECK(reduce_action(&page, ACTION_REBOOT) == EXIT_REBOOT);
    CHECK(tap(&state, page, 720, 530) == ACTION_FASTBOOT);
    CHECK(reduce_action(&page, ACTION_FASTBOOT) == EXIT_FASTBOOT);
    CHECK(tap(&state, page, 720, 680) == ACTION_SHELL);
    CHECK(reduce_action(&page, ACTION_SHELL) == EXIT_SHELL);
    CHECK(tap(&state, page, 720, 980) == ACTION_POWEROFF);
    CHECK(reduce_action(&page, ACTION_POWEROFF) == EXIT_POWEROFF);
    /* YES means nothing outside the split confirmation page. */
    CHECK(reduce_action(&page, ACTION_YES) == -1);
    CHECK(page == PAGE_RECOVERY);

    /* Splitting needs the recovery page, its button, then YES. */
    CHECK(tap(&state, page, 720, 830) == ACTION_SPLIT);
    CHECK(reduce_action(&page, ACTION_SPLIT) == -1);
    CHECK(page == PAGE_CONFIRM_SPLIT);
    CHECK(!page_is_timed(page));
    CHECK(reduce_action(&page, ACTION_REBOOT) == -1);
    CHECK(reduce_action(&page, ACTION_SPLIT) == -1);
    CHECK(tap(&state, page, 720, 990) == ACTION_BACK);
    CHECK(reduce_action(&page, ACTION_BACK) == -1);
    CHECK(page == PAGE_RECOVERY);
    CHECK(reduce_action(&page, ACTION_SPLIT) == -1);
    CHECK(tap(&state, page, 720, 700) == ACTION_YES);
    CHECK(reduce_action(&page, ACTION_YES) == EXIT_SPLIT);

    /* The notice page has no way out except a signal. */
    page = PAGE_NOTICE;
    CHECK(!page_is_timed(page));
    CHECK(reduce_action(&page, ACTION_YES) == -1);
    CHECK(reduce_action(&page, ACTION_LINUX) == -1);
    CHECK(reduce_action(&page, ACTION_REBOOT) == -1);
    CHECK(page == PAGE_NOTICE);
    page = PAGE_RECOVERY;
    CHECK(reduce_action(&page, ACTION_LINUX) == -1);
    CHECK(page == PAGE_RECOVERY);

    /* The shell page can never continue to Linux or go back. */
    page = PAGE_SHELL;
    CHECK(!page_is_timed(page));
    CHECK(reduce_action(&page, ACTION_LINUX) == -1);
    CHECK(reduce_action(&page, ACTION_BACK) == -1);
    CHECK(reduce_action(&page, ACTION_SHELL) == -1);
    CHECK(page == PAGE_SHELL);
    CHECK(tap(&state, page, 720, 600) == ACTION_REBOOT);
    CHECK(reduce_action(&page, ACTION_REBOOT) == EXIT_REBOOT);
    CHECK(reduce_action(&page, ACTION_FASTBOOT) == EXIT_FASTBOOT);
    CHECK(reduce_action(&page, ACTION_POWEROFF) == EXIT_POWEROFF);

    /* A press dragged off its original button must not activate anything. */
    CHECK(touch_state_init(&state, 0, 1439, 720, 0, 1439, 525) == 0);
    event = input_event(EV_KEY, BTN_TOUCH, 1);
    CHECK(touch_event(&state, PAGE_MAIN, &event) == ACTION_NONE);
    event = input_event(EV_ABS, ABS_MT_POSITION_Y, 1200);
    CHECK(touch_event(&state, PAGE_MAIN, &event) == ACTION_NONE);
    event = input_event(EV_KEY, BTN_TOUCH, 0);
    CHECK(touch_event(&state, PAGE_MAIN, &event) == ACTION_NONE);

    /* Raw touch coordinates exercise the actual rectangles at both ranges. */
    ubuntu_raw_x = 100 + (int32_t)(((int64_t)720 * 4000) / 1439);
    ubuntu_raw_y = 200 + (int32_t)(((int64_t)525 * 4000) / 1439);
    recovery_raw_y = 200 + (int32_t)(((int64_t)1005 * 4000) / 1439);
    shell_raw_y = 200 + (int32_t)(((int64_t)685 * 4000) / 1439);
    CHECK(touch_state_init(&state, 100, 4100, ubuntu_raw_x,
                           200, 4200, ubuntu_raw_y) == 0);
    CHECK(tap(&state, PAGE_MAIN, ubuntu_raw_x, ubuntu_raw_y) == ACTION_LINUX);
    CHECK(tap(&state, PAGE_MAIN, ubuntu_raw_x, recovery_raw_y) == ACTION_RECOVERY);
    CHECK(tap(&state, PAGE_RECOVERY, ubuntu_raw_x, shell_raw_y) == ACTION_SHELL);

    event = input_event(EV_SYN, SYN_DROPPED, 0);
    CHECK(touch_event(&state, PAGE_MAIN, &event) == ACTION_NONE);
    return 0;
}

static int write_ppm(const char *path, const struct canvas *canvas)
{
    FILE *file = fopen(path, "wb");
    uint8_t row[MENU_WIDTH * 3];
    int y;

    if (file == NULL) {
        perror(path);
        return -1;
    }
    if (fprintf(file, "P6\n%d %d\n255\n", MENU_WIDTH, MENU_HEIGHT) < 0) {
        (void)fclose(file);
        return -1;
    }
    for (y = 0; y < MENU_HEIGHT; ++y) {
        int x;
        for (x = 0; x < MENU_WIDTH; ++x) {
            uint32_t pixel = canvas->pixels[(size_t)y * canvas->stride + (size_t)x];
            row[x * 3] = (uint8_t)(pixel >> 16);
            row[x * 3 + 1] = (uint8_t)(pixel >> 8);
            row[x * 3 + 2] = (uint8_t)pixel;
        }
        if (fwrite(row, 1, sizeof(row), file) != sizeof(row)) {
            perror("fwrite PPM");
            (void)fclose(file);
            return -1;
        }
    }
    if (fclose(file) != 0) {
        perror("fclose PPM");
        return -1;
    }
    return 0;
}

static int test_renderer_and_dump(void)
{
    const size_t count = (size_t)MENU_WIDTH * MENU_HEIGHT;
    const size_t guard_count = 16;
    uint32_t *pixels = (uint32_t *)malloc((count + guard_count) * sizeof(*pixels));
    struct canvas canvas;
    size_t i;
    int result = -1;

    if (pixels == NULL) {
        perror("malloc test framebuffer");
        return -1;
    }
    canvas.pixels = pixels;
    canvas.stride = MENU_WIDTH;

    memset(pixels, 0, count * sizeof(*pixels));
    for (i = 0; i < guard_count; ++i)
        pixels[count + i] = 0xdeadbeefu;

    render_menu(&canvas, PAGE_MAIN, MENU_TIMEOUT_SECONDS);
    CHECK(pixels[0] == COLOR_BACKGROUND);
    CHECK(pixels[(LINUX_RECT.y + 12) * MENU_WIDTH + LINUX_RECT.x + 12] ==
          COLOR_LINUX);
    CHECK(pixels[(RECOVERY_RECT.y + 12) * MENU_WIDTH + RECOVERY_RECT.x + 12] ==
          COLOR_RECOVERY);
    render_countdown(&canvas, "STARTING LINUX...");
    CHECK(pixels[(LINUX_RECT.y + 12) * MENU_WIDTH + LINUX_RECT.x + 12] ==
          COLOR_LINUX);
    CHECK(pixels[(RECOVERY_RECT.y + 12) * MENU_WIDTH + RECOVERY_RECT.x + 12] ==
          COLOR_RECOVERY);
    render_menu(&canvas, PAGE_MAIN, MENU_TIMEOUT_SECONDS);
    CHECK(write_ppm("menu-test-main.ppm", &canvas) == 0);

    render_menu(&canvas, PAGE_RECOVERY, 0);
    CHECK(pixels[0] == COLOR_BACKGROUND);
    CHECK(pixels[(R_REBOOT_RECT.y + 12) * MENU_WIDTH + R_REBOOT_RECT.x + 12] ==
          COLOR_REBOOT);
    CHECK(pixels[(R_SHELL_RECT.y + 12) * MENU_WIDTH + R_SHELL_RECT.x + 12] ==
          COLOR_SHELL);
    CHECK(pixels[(R_BACK_RECT.y + 12) * MENU_WIDTH + R_BACK_RECT.x + 12] ==
          COLOR_BACK);
    CHECK(pixels[(R_SPLIT_RECT.y + 12) * MENU_WIDTH + R_SPLIT_RECT.x + 12] ==
          COLOR_SPLIT);
    CHECK(write_ppm("menu-test-recovery.ppm", &canvas) == 0);

    render_menu(&canvas, PAGE_CONFIRM_ANDROID, 0);
    CHECK(pixels[(YES_RECT.y + 12) * MENU_WIDTH + YES_RECT.x + 12] == COLOR_ANDROID);
    CHECK(write_ppm("menu-test-android.ppm", &canvas) == 0);

    render_menu(&canvas, PAGE_CONFIRM_SPLIT, 0);
    CHECK(pixels[(YES_RECT.y + 12) * MENU_WIDTH + YES_RECT.x + 12] ==
          COLOR_POWEROFF);
    CHECK(write_ppm("menu-test-split.ppm", &canvas) == 0);

    notice_lines[0] = "SPLITTING THE DISK";
    notice_lines[1] = "KEEP THE POWER ON";
    render_menu(&canvas, PAGE_NOTICE, 0);
    CHECK(pixels[0] == COLOR_BACKGROUND);
    CHECK(write_ppm("menu-test-notice.ppm", &canvas) == 0);

    render_menu(&canvas, PAGE_SHELL, 0);
    CHECK(pixels[0] == COLOR_BACKGROUND);
    CHECK(pixels[(S_POWEROFF_RECT.y + 12) * MENU_WIDTH + S_POWEROFF_RECT.x + 12] ==
          COLOR_POWEROFF);
    CHECK(write_ppm("menu-test-shell.ppm", &canvas) == 0);

    for (i = 0; i < guard_count; ++i)
        CHECK(pixels[count + i] == 0xdeadbeefu);
    result = 0;
    free(pixels);
    return result;
}

int main(void)
{
    if (test_layout() < 0)
        return 1;
    puts("PASS layout and hit testing");
    if (test_touch_and_state_machine() < 0)
        return 1;
    puts("PASS touch mapping, release semantics, and confirmation state");
    if (test_renderer_and_dump() < 0)
        return 1;
    puts("PASS renderer bounds and colors");
    puts("Wrote menu-test-main.ppm, menu-test-recovery.ppm and menu-test-shell.ppm");
    puts("All MENU_TEST tests passed");
    return 0;
}

#endif /* MENU_TEST */
