#include "denver_board.h"
#include <string.h>

enum {
    LCD_ACQUIRE = 0x0201e3e4,
    LCD_PRESENT = 0x0201f3b8,
    LCD_PENDING = 0x0209e068,
    LCD_POOL_MODE = 0x0209e975,
    LCD_FREE_LIST_0 = 0x020a2844,
    LCD_FREE_LIST_1 = 0x020a28e8,
    LCD_BUFFER_A = 0x020b1fc0,
    LCD_BUFFER_B = 0x020cffc0,
    LCD_BUFFER_C = 0x020edfc0,
    TOUCH_STATE = 0x020a0230,
    KEY_STATE = 0x020970b0,
    KEY_POLL = 0x020030c4,
    GET_TICKS = 0x02032128,
    DELAY_TICKS = 0x02032148,
    HEAP_ALLOC = 0x0204afb4,
    HEAP_FREE = 0x0204b098,
    HEAP_FREE_MAX = 0x0204b18c,
    BATT_BUCKET = 0x0208baa0,
    USB_BATTERY_POLL = 0x0200cb14,
    USB_MODE = 0x020a10db,
    LCD_CTRL = 0x02002ab8,
    RTC_READ = 0x02047f44,
    RTC_SET = 0x020488d8,
};

static inline uint32_t write_luma(uint16_t pixel, uint8_t *luma)
{
    const unsigned red = (pixel >> 11) & 31;
    const unsigned green = (pixel >> 5) & 63;
    const unsigned blue = pixel & 31;
    const int r = (int)((red << 3) | (red >> 2));
    const int g = (int)((green << 2) | (green >> 4));
    const int b = (int)((blue << 3) | (blue >> 2));
    *luma = (uint8_t)(16 + (66 * r + 129 * g + 25 * b + 128) / 256);
    // Four 8-bit components fit in each 10-bit lane without carry.
    return (uint32_t)r | (uint32_t)g << 10 | (uint32_t)b << 20;
}

bool denver_frame_rect(uint8_t *frame, const uint16_t *rgb565, unsigned x, unsigned y,
                       unsigned width, unsigned height, unsigned stride_pixels)
{
    if (!frame || !rgb565 || x >= DENVER_WIDTH || y >= DENVER_HEIGHT ||
        !width || width > DENVER_WIDTH - x || !height || height > DENVER_HEIGHT - y ||
        ((x | y | width | height) & 1u) || stride_pixels < width)
        return false;
    uint8_t *row = frame + y * DENVER_STRIDE + x;
    uint8_t *chroma = frame + DENVER_STRIDE * (DENVER_HEIGHT + y / 2) + x;
    for (unsigned dy = 0; dy < height; dy += 2) {
        const uint16_t *upper = rgb565 + dy * stride_pixels;
        const uint16_t *lower = upper + stride_pixels;
        for (unsigned dx = 0; dx < width; dx += 2) {
            uint32_t sum = write_luma(upper[dx], row + dx);
            sum += write_luma(upper[dx + 1], row + dx + 1);
            sum += write_luma(lower[dx], row + DENVER_STRIDE + dx);
            sum += write_luma(lower[dx + 1], row + DENVER_STRIDE + dx + 1);
            const int r = sum & 1023;
            const int g = (sum >> 10) & 1023;
            const int b = sum >> 20;
            chroma[dx] = (uint8_t)((131584 + 112 * r - 94 * g - 18 * b) >> 10);
            chroma[dx + 1] = (uint8_t)((131584 - 38 * r - 74 * g + 112 * b) >> 10);
        }
        row += DENVER_STRIDE * 2;
        chroma += DENVER_STRIDE;
    }
    return true;
}

uint32_t denver_ticks(void)
{
    return ((uint32_t (*)(void))(uintptr_t)GET_TICKS)();
}

void *denver_alloc(uint32_t bytes, uint32_t alignment)
{
    return ((void *(*)(uint32_t, uint32_t))(uintptr_t)HEAP_ALLOC)(bytes, alignment);
}

void denver_free(void *pointer)
{
    ((void (*)(void *))(uintptr_t)HEAP_FREE)(pointer);
}

uint32_t denver_heap_largest_free(void)
{
    return ((uint32_t (*)(void))(uintptr_t)HEAP_FREE_MAX)();
}

void denver_idle_tick(void)
{
    ((void (*)(uint32_t))(uintptr_t)DELAY_TICKS)(1);
}

int denver_volume_button(bool poll_stock_keys)
{
    static uint32_t previous_raw;
    static int32_t previous_edge;
    static uint32_t last_event;
    static bool initialized;
    static uint32_t last_poll;
    const uint32_t now = denver_ticks();
    if (poll_stock_keys && (!initialized || now != last_poll)) {
        last_poll = now;
        ((unsigned (*)(void))(uintptr_t)KEY_POLL)();
    }
    volatile const uint32_t *state = (volatile const uint32_t *)(uintptr_t)KEY_STATE;
    const int32_t edge = (int32_t)state[1];
    const uint32_t raw = state[2];
    const bool changed = raw != previous_raw ||
        ((edge == 1 || edge == -1) && previous_edge != 1 && previous_edge != -1);
    previous_raw = raw;
    previous_edge = edge;
    if (!initialized) {
        initialized = true;
        return 0;
    }
    if (!changed || (raw != 34 && raw != 35))
        return 0;
    if (now - last_event < 180)
        return 0;
    last_event = now;
    return raw == 35 ? 1 : -1;
}

static bool s_screen_blanked = false;
static bool wake_touch_held;

bool denver_screen_is_blanked(void)
{
    return s_screen_blanked;
}

void denver_screen_set_blanked(bool blanked)
{
    s_screen_blanked = blanked;
    denver_lcd_set_backlight(blanked ? 0 : 100);
}

bool denver_power_button(bool poll_stock_keys)
{
    static uint32_t previous_raw;
    static uint32_t last_power_time;
    const uint32_t now = denver_ticks();
    if (poll_stock_keys) {
        ((unsigned (*)(void))(uintptr_t)KEY_POLL)();
    }
    volatile const uint32_t *state = (volatile const uint32_t *)(uintptr_t)KEY_STATE;
    const uint32_t raw = state[2];
    const bool pressed = (raw == 41 || raw == 43);
    const bool edge = pressed && (previous_raw != 41 && previous_raw != 43);
    previous_raw = raw;
    if (edge && (now - last_power_time >= 350)) {
        last_power_time = now;
        return true;
    }
    return false;
}

static uint32_t last_touch_interaction_ms;

struct denver_touch denver_touch_read(void)
{
    volatile const uint32_t *touch = (volatile const uint32_t *)(uintptr_t)TOUCH_STATE;
    const uint32_t x = touch[3];
    const uint32_t y = touch[4];
    const uint32_t released = touch[6];
    const uint32_t special = touch[7];
    const bool inside = x < DENVER_WIDTH && y < DENVER_HEIGHT;
    bool down = inside && released == 0 && (special == 1 || special == 2);
    bool back = special == 4;
    if (down || back) {
        last_touch_interaction_ms = denver_ticks();
    }
    if (s_screen_blanked && (down || back)) {
        // Any touch interaction wakes the screen back up
        denver_screen_set_blanked(false);
        wake_touch_held = true;
    }
    if (wake_touch_held) {
        if (!down && !back) wake_touch_held = false;
        down = back = false;
    }
    return (struct denver_touch){
        .x = inside ? (uint16_t)x : 0,
        .y = inside ? (uint16_t)y : 0,
        .down = down,
        .back = back,
    };
}

uint32_t denver_touch_last_interaction_ms(void)
{
    return last_touch_interaction_ms;
}

bool denver_touch_is_pressed(void)
{
    volatile const uint32_t *touch = (volatile const uint32_t *)(uintptr_t)TOUCH_STATE;
    const uint32_t x = touch[3];
    const uint32_t y = touch[4];
    const uint32_t released = touch[6];
    const uint32_t special = touch[7];
    return (x < DENVER_WIDTH && y < DENVER_HEIGHT && released == 0 && (special == 1 || special == 2));
}

uint8_t denver_battery_level(void)
{
    return *(volatile const uint8_t *)(uintptr_t)BATT_BUCKET;
}

bool denver_poll_usb_host(void)
{
    // The installed player occupies the stock event loop. Run its detection
    // step, then let stock dispatch the resulting event after Lyra exits.
    ((void (*)(void))(uintptr_t)USB_BATTERY_POLL)();
    return *(volatile const uint8_t *)(uintptr_t)USB_MODE == 2;
}

bool denver_rtc_set(uint16_t year, uint8_t month, uint8_t day,
                    uint8_t hour, uint8_t minute, uint8_t second)
{
    struct {
        uint16_t year;
        uint8_t month, day, hour, minute, second, pad;
        uint32_t counter;
    } time = {year, month, day, hour, minute, second, 0, 0}, check;
    static const uint8_t month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (year < 2001 || year > 2099 || month < 1 || month > 12 || day < 1 ||
        day > month_days[month - 1] + (month == 2 && year % 4 == 0) ||
        hour > 23 || minute > 59 || second > 59) return false;
    ((void (*)(const void *))(uintptr_t)RTC_SET)(&time);
    ((void (*)(void *))(uintptr_t)RTC_READ)(&check);
    return check.year == year && check.month == month && check.day == day &&
           check.hour == hour && check.minute == minute;
}

bool denver_rtc_now(uint16_t *year, uint8_t *month, uint8_t *day, uint8_t *hour, uint8_t *minute)
{
    static struct {
        uint16_t year;
        uint8_t month, day, hour, minute;
        bool valid;
    } cached;
    static uint32_t last_poll;
    const uint32_t now = denver_ticks();
    if (cached.valid && (now - last_poll < 1000)) {
        if (year) *year = cached.year;
        if (month) *month = cached.month;
        if (day) *day = cached.day;
        if (hour) *hour = cached.hour;
        if (minute) *minute = cached.minute;
        return true;
    }
    struct {
        uint16_t year;
        uint8_t month;
        uint8_t day;
        uint8_t hour;
        uint8_t minute;
        uint8_t second;
        uint8_t pad[5];
    } raw;
    memset(&raw, 0, sizeof(raw));
    ((void (*)(void *))(uintptr_t)RTC_READ)(&raw);
    if (raw.year < 2000 || raw.year > 2099 ||
        raw.month < 1 || raw.month > 12 ||
        raw.day < 1 || raw.day > 31 ||
        raw.hour > 23 || raw.minute > 59) {
        return false;
    }
    cached.year = raw.year;
    cached.month = raw.month;
    cached.day = raw.day;
    cached.hour = raw.hour;
    cached.minute = raw.minute;
    cached.valid = true;
    last_poll = now;
    if (year) *year = raw.year;
    if (month) *month = raw.month;
    if (day) *day = raw.day;
    if (hour) *hour = raw.hour;
    if (minute) *minute = raw.minute;
    return true;
}

bool denver_lcd_set_backlight(uint8_t percent)
{
    int (*lcd_ctrl)(uint32_t, uint32_t, uint32_t) =
        (int (*)(uint32_t, uint32_t, uint32_t))(uintptr_t)LCD_CTRL;
    const uint32_t on = percent > 0 ? 1u : 0u;
    // Stock OpenRISC convention: r3 = handle (ignored), r4 = 0x20000004, r5 = on (1/0)
    lcd_ctrl(0u, 0x20000004u, on);
    return true;
}

uint8_t *denver_frame_begin(const uint8_t *previous, bool full_redraw)
{
    // The stock acquire helper dereferences its pending descriptor even
    // when both buffers are still owned by the LCD driver.
    const volatile uintptr_t *pending = (const volatile uintptr_t *)(uintptr_t)LCD_PENDING;
    if (!*pending) {
        const volatile uint8_t *mode = (const volatile uint8_t *)(uintptr_t)LCD_POOL_MODE;
        const uintptr_t list = *mode ? LCD_FREE_LIST_0 : LCD_FREE_LIST_1;
        if (!*(const volatile uintptr_t *)list)
            return NULL;
    }
    // With flag 1 the stock helper reads another game's background buffer.
    // Game 4 doesn't allocate that buffer. Lyra supplies every pixel itself.
    const uintptr_t frame = ((uintptr_t (*)(unsigned))(uintptr_t)LCD_ACQUIRE)(0);
    if (frame != LCD_BUFFER_A && frame != LCD_BUFFER_B && frame != LCD_BUFFER_C)
        return NULL;
    uint8_t *destination = (uint8_t *)frame;
    // The strips will replace every visible pixel. The terminal 16 bytes
    // of each hardware row are stride padding.
    if (full_redraw) return destination;
    if (!previous) {
        const unsigned luma_bytes = DENVER_STRIDE * DENVER_HEIGHT;
        memset(destination, 16, luma_bytes);
        memset(destination + luma_bytes, 128, DENVER_FRAME_BYTES - luma_bytes);
    } else if (destination != previous) {
        memcpy(destination, previous, DENVER_FRAME_BYTES);
    }
    return destination;
}

void denver_frame_present(uint8_t *frame)
{
    ((void (*)(uintptr_t))(uintptr_t)LCD_PRESENT)((uintptr_t)frame);
}
