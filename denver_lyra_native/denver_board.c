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
    TASK_START = 0x02007498,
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

void denver_idle_ms(uint32_t ms)
{
    ((void (*)(uint32_t))(uintptr_t)DELAY_TICKS)(ms ? ms : 1u);
}

int denver_volume_button(bool poll_stock_keys)
{
    static bool initialized;
    static bool wait_release;
    static uint32_t last_poll;
    static uint32_t held_key = 0;
    static uint32_t press_start_ms = 0;
    static bool long_triggered = false;

    const uint32_t now = denver_ticks();
    if (poll_stock_keys && (!initialized || now != last_poll)) {
        last_poll = now;
        ((unsigned (*)(void))(uintptr_t)KEY_POLL)();
    }
    volatile const uint32_t *state = (volatile const uint32_t *)(uintptr_t)KEY_STATE;
    const uint32_t raw = state[2];
    if (!initialized) {
        initialized = true;
        wait_release = (raw == 34 || raw == 35);
        return 0;
    }
    if (wait_release) {
        if (raw != 34 && raw != 35) wait_release = false;
        return 0;
    }

    // Button down edge: user just pressed Vol- (34) or Vol+ (35)
    if ((raw == 34 || raw == 35) && held_key == 0) {
        held_key = raw;
        press_start_ms = now;
        long_triggered = false;
        denver_touch_reset_inactivity();
        return 0;
    }

    // Key is being held down
    if (held_key != 0 && raw == held_key) {
        if (!long_triggered && (now - press_start_ms >= 500)) {
            long_triggered = true;
            denver_touch_reset_inactivity();
            // Long-press (>500ms): Vol+ (35) -> +2 (Next Track), Vol- (34) -> -2 (Prev Track)
            return held_key == 35 ? 2 : -2;
        }
        return 0;
    }

    // Key released: user released the button
    if (held_key != 0 && raw != held_key) {
        const uint32_t released_key = held_key;
        const bool was_long = long_triggered;
        held_key = 0;
        long_triggered = false;
        denver_touch_reset_inactivity();

        // If long press already fired, do not fire a tap on release
        if (was_long) {
            return 0;
        }
        // Short tap: Vol+ (35) -> +1 (Volume Up), Vol- (34) -> -1 (Volume Down)
        return released_key == 35 ? 1 : -1;
    }

    return 0;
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
    if (!blanked) {
        wake_touch_held = true;
    }
}

int denver_power_button(bool poll_stock_keys)
{
    static bool initialized;
    static bool previous_pressed;
    static bool long_fired;
    static uint32_t press_start_time;
    static uint32_t last_power_time;
    const uint32_t now = denver_ticks();
    if (poll_stock_keys) {
        ((unsigned (*)(void))(uintptr_t)KEY_POLL)();
    }
    volatile const uint32_t *state = (volatile const uint32_t *)(uintptr_t)KEY_STATE;
    const uint32_t raw = state[2];
    // Stock KEY_POLL hides keycode 41 for 30 polls while incrementing state[4]
    // (0x020970c0) to distinguish short press (41 on release) vs long press (43).
    // Reading state[4] > 0 fires on the immediate debounced press (~30ms) so a
    // quick tap toggles the screen without holding, while holding >=1.2s (or
    // stock long-press keycode 43 after >=1.0s) triggers clean system power-off.
    const bool pressed = (state[4] > 0u) || (raw == 41u || raw == 43u);
    if (!initialized) {
        initialized = true;
        previous_pressed = pressed;
        long_fired = pressed;
        press_start_time = now;
        return 0;
    }
    const bool edge = pressed && !previous_pressed;
    previous_pressed = pressed;
    if (!pressed) {
        long_fired = false;
        return 0;
    }
    if (edge) {
        press_start_time = now;
        long_fired = false;
        if (now - last_power_time >= 350u) {
            last_power_time = now;
            denver_touch_reset_inactivity();
            return 1;
        }
        return 0;
    }
    if (!long_fired) {
        const uint32_t held_ms = now - press_start_time;
        if (held_ms >= 1200u || (raw == 43u && held_ms >= 800u)) {
            long_fired = true;
            denver_touch_reset_inactivity();
            return 2;
        }
    }
    return 0;
}

void denver_request_power_off(void)
{
    // Identical to stock games at 0x0202160c / 0x02021c60:
    // stock_task_start(TASK_POWER_OFF=1, 0) queues clean PMIC shutdown on exit.
    ((void (*)(uint32_t, uint32_t))(uintptr_t)TASK_START)(1u, 0u);
}

static uint32_t last_touch_interaction_ms;

struct denver_touch denver_touch_read(void)
{
    if (s_screen_blanked) {
        return (struct denver_touch){
            .x = 0,
            .y = 0,
            .down = false,
            .back = false,
        };
    }
    volatile const uint32_t *touch = (volatile const uint32_t *)(uintptr_t)TOUCH_STATE;
    const uint32_t x = touch[3];
    const uint32_t y = touch[4];
    const uint32_t released = touch[6];
    const uint32_t special = touch[7];
    const bool inside = x < DENVER_WIDTH && y < DENVER_HEIGHT;
    bool down = inside && released == 0 && (special == 1 || special == 2);
    bool back = special == 4;
    if (wake_touch_held) {
        if (!down && !back) wake_touch_held = false;
        down = back = false;
    }
    if (down || back) {
        last_touch_interaction_ms = denver_ticks();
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
    if (!last_touch_interaction_ms) last_touch_interaction_ms = denver_ticks();
    return last_touch_interaction_ms;
}

void denver_touch_reset_inactivity(void)
{
    last_touch_interaction_ms = denver_ticks();
}

bool denver_touch_is_pressed(void)
{
    if (s_screen_blanked) return false;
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

static struct {
    uint16_t year;
    uint8_t month, day, hour, minute;
    bool valid;
} rtc_cached;
static uint32_t rtc_last_poll;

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
    rtc_cached.valid = false;
    return check.year == year && check.month == month && check.day == day &&
           check.hour == hour && check.minute == minute;
}

bool denver_rtc_now(uint16_t *year, uint8_t *month, uint8_t *day, uint8_t *hour, uint8_t *minute)
{
    const uint32_t now = denver_ticks();
    if (rtc_cached.valid && (now - rtc_last_poll < 1000)) {
        if (year) *year = rtc_cached.year;
        if (month) *month = rtc_cached.month;
        if (day) *day = rtc_cached.day;
        if (hour) *hour = rtc_cached.hour;
        if (minute) *minute = rtc_cached.minute;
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
    rtc_cached.year = raw.year;
    rtc_cached.month = raw.month;
    rtc_cached.day = raw.day;
    rtc_cached.hour = raw.hour;
    rtc_cached.minute = raw.minute;
    rtc_cached.valid = true;
    rtc_last_poll = now;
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

