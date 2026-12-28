#include "bridge.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <power/power_service/power.h>
#include <storage/storage.h>
#include <toolbox/saved_struct.h>

/* From the SDK's libu8g2.a (fap_libs): the firmware API does not export them. */
extern const uint8_t u8g2_font_t0_11b_mr[]; /* bold, 6 px per character */
extern const uint8_t u8g2_font_4x6_mn[]; /* digits, 4 px per character */

typedef enum {
    ScreenStatus,
    ScreenMenu,
    ScreenWiring,
    ScreenSigmaStar,
    ScreenSigmaStarLog,
    ScreenDialog,
} Screen;

typedef enum {
    MenuSigmaStar,
    MenuMode,
    MenuEngine,
    MenuSpeed,
    MenuBaud,
    MenuSignals,
    MenuWiring,
} MenuItem;

static const MenuItem i2c_menu[] =
    {MenuSigmaStar, MenuMode, MenuEngine, MenuSpeed, MenuSignals, MenuWiring};
static const MenuItem uart_menu[] = {MenuMode, MenuSigmaStar, MenuBaud, MenuSignals, MenuWiring};

/* Values of "Baud rate" */
static const uint32_t uart_bauds[] = {
    BRIDGE_UART_BAUD_AUTO, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600};

/* "Vibro & sound" is the only setting kept between launches */
#define SETTINGS_PATH    APP_DATA_PATH("settings")
#define SETTINGS_MAGIC   0x4D
#define SETTINGS_VERSION 1

/* sequence_success and sequence_error without the vibration and the notes. The LED blinks: while
 * USB powers the Flipper it is already lit by the charging indicator, red or green. A notification
 * writes all three colors over the indicator, so "off" is dark, and the indicator comes back after
 * the sequence. The last pause keeps the third flash apart from an indicator of the same color. */
static const NotificationSequence led_success = {
    &message_display_backlight_on,
    &message_green_255,
    &message_delay_100,
    &message_green_0,
    &message_delay_100,
    &message_green_255,
    &message_delay_100,
    &message_green_0,
    &message_delay_100,
    &message_green_255,
    &message_delay_100,
    &message_green_0,
    &message_delay_100,
    NULL,
};
static const NotificationSequence led_error = {
    &message_display_backlight_on,
    &message_red_255,
    &message_delay_100,
    &message_red_0,
    &message_delay_100,
    &message_red_255,
    &message_delay_100,
    &message_red_0,
    &message_delay_100,
    &message_red_255,
    &message_delay_100,
    &message_red_0,
    &message_delay_100,
    NULL,
};

/* Actions that interrupt the host */
typedef enum {
    ActionExit,
    ActionSwitchToUart,
    ActionSwitchToI2c,
    ActionStartIsp,
} Action;

typedef struct {
    const char* title;
    const char* text[2];
    const char* confirm; /* label of the Right button; NULL: a message closed with OK */
    Action action; /* what Right does */
} Dialog;

#define HOST_ACTIVE_MS 2000 /* the host uses the I2C bus if its last operation is newer */

static const Dialog confirm_i2c[] = {
    [ActionExit] =
        {"Exit during transfer?",
         {"Host is using the I2C bus.", "USB will reconnect."},
         "Exit",
         ActionExit},
    [ActionSwitchToUart] =
        {"Switch to UART now?",
         {"Host is using the I2C bus.", "USB will reconnect."},
         "Switch",
         ActionSwitchToUart},
    [ActionStartIsp] =
        {"Start ISP now?",
         {"Host is using the I2C bus.", "Its next request cancels ISP."},
         "Start",
         ActionStartIsp},
};

static const Dialog confirm_uart[] = {
    [ActionExit] =
        {"Exit UART console?",
         {"Host has the USB port open.", "USB will reconnect."},
         "Exit",
         ActionExit},
    [ActionSwitchToI2c] =
        {"Switch to I2C now?",
         {"Host has the USB port open.", "USB will reconnect."},
         "Switch",
         ActionSwitchToI2c},
    [ActionStartIsp] =
        {"Start ISP now?",
         {"Host has the USB port open.", "USB will reconnect."},
         "Start",
         ActionStartIsp},
};

static const Dialog isp_cancelled = {
    .title = "ISP start cancelled",
    .text = {"Host sent an I2C request", "and took over the bus."},
};

static const Dialog uart_unavailable = {
    .title = "UART unavailable",
    .text = {"LPUART is in use by the", "system. Still in I2C mode."},
};

/* Progress of the latest SigmaStar start */
typedef enum {
    IspStagePowerOff, /* step 1: 0x49 answers or has just stopped */
    IspStagePowerOn, /* step 2: waiting for 0x49, then the start sequence */
    IspStageReady,
    IspStageFailed,
    IspStageTakenOver,
} IspStage;

#define ISP_WIRING_HINT_MS 10000 /* on each step */
#define ISP_LOG_ROWS       5

typedef enum {
    AppEventInput,
    AppEventExit,
} AppEventType;

typedef struct {
    AppEventType type;
    InputEvent input;
} AppEvent;

typedef struct {
    FuriMessageQueue* queue;
    ViewPort* view_port;
    Gui* gui;
    Bridge* bridge;
    volatile Screen screen;
    volatile MenuItem menu_item;
    /* Mode of the menu's item list. The bridge switches modes asynchronously, so only the main
     * loop updates this copy: drawing and input handling see the same list. */
    volatile bool menu_console;
    volatile bool signals_on; /* "Vibro & sound" */
    volatile uint32_t ss_attempt;
    volatile size_t log_first; /* first step shown in the ISP log */
    IspStage isp_stage; /* already signalled */
    volatile uint32_t step1_tick; /* when the attempt started or came back to step 1 */
    const Dialog* volatile dialog; /* set before switching to ScreenDialog */
    Screen dialog_origin; /* where "Stay" returns to */
    bool dialog_pressed; /* a key went down in the dialog or "ISP ready", not before */
    uint32_t uart_failures; /* already reported */
} App;

static IspStage isp_stage(const BridgeState* st, uint32_t attempt) {
    if(st->ss_attempt != attempt) return IspStagePowerOff; /* the worker has not started it yet */
    switch(st->ss_phase) {
    case SsPhaseWaiting:
        return st->ss_starting || st->ss_silent_ms >= SS_SILENCE_MS ? IspStagePowerOn :
                                                                      IspStagePowerOff;
    case SsPhaseTakenOver:
        return IspStageTakenOver;
    default: /* also SsPhaseIdle: a host request came right after the result */
        return st->isp_ready ? IspStageReady : IspStageFailed;
    }
}

static const char* status_name(uint8_t status) {
    switch(status) {
    case BRIDGE_ST_OK:
        return "OK";
    case BRIDGE_ST_NACK:
        return "NACK";
    default:
        return "BUS ERR";
    }
}

static const char* format_grouped_number(char* end, uint64_t number) {
    char* digits = end;
    *digits = '\0';
    size_t group = 0;
    do {
        *--digits = (char)('0' + number % 10);
        number /= 10;
        if(number && ++group == 3) {
            *--digits = ' ';
            group = 0;
        }
    } while(number);
    return digits;
}

static void draw_link_header(Canvas* canvas, const BridgeState* st, const char* title) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, title);
    canvas_set_font(canvas, FontSecondary);
    const char* usb = !st->usb_connected ? "USB: off" : st->usb_port_open ? "USB: open" : "USB: on";
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, usb);
}

static void draw_status_subtitle(Canvas* canvas, const char* left, const char* right) {
    canvas_draw_str(canvas, 2, 20, left);
    /* "HW 400 kHz" with "W 0x49 BUS ERR", or "Auto 460800 8N1" with "Lost>9 999", needs the right
     * margin for a visible gap. */
    bool tight = canvas_string_width(canvas, left) + canvas_string_width(canvas, right) > 121;
    canvas_draw_str_aligned(canvas, tight ? 128 : 126, 20, AlignRight, AlignBottom, right);
    canvas_draw_line(canvas, 2, 24, 125, 24);
}

static void draw_byte_counter(
    Canvas* canvas, int32_t y, const char* label, const char* detail, uint64_t bytes) {
    char text[sizeof("18 446 744 073 709 551 615")];
    char* end = text + sizeof(text) - 1;
    const char* digits = format_grouped_number(end, bytes);

    canvas_set_custom_u8g2_font(canvas, u8g2_font_t0_11b_mr);
    canvas_draw_str(canvas, 2, y, label);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 14, y, ":");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 17, y, detail);

    /* Fixed digit cells line up between rows. Only longer totals need the small font. */
    bool small = bytes > 999999999999ULL;
    canvas_set_custom_u8g2_font(canvas, small ? u8g2_font_4x6_mn : u8g2_font_t0_11b_mr);
    int32_t x = 127;
    while(end != digits) {
        char digit = *--end;
        if(digit == ' ') {
            x -= small ? 1 : 3;
        } else {
            x -= small ? 4 : 6;
            canvas_draw_glyph(canvas, x, y, digit);
        }
    }
}

static void format_error_count(char* text, size_t size, const char* label, uint32_t count) {
    if(count > 99) {
        snprintf(text, size, "%s>99", label);
    } else {
        snprintf(text, size, "%s %lu", label, count);
    }
}

static void draw_i2c_status(Canvas* canvas, const BridgeState* st) {
    char line[24];
    char transfer[24];
    canvas_draw_str(canvas, 22, 9, st->isp_ready ? "ISP: OK" : "ISP: ?");

    const BridgeI2cTransfer* last = &st->i2c_last;
    if(last->operation == BridgeI2cNone) {
        snprintf(transfer, sizeof(transfer), "No transfers");
    } else {
        snprintf(
            transfer,
            sizeof(transfer),
            "%c 0x%02X %s",
            last->operation == BridgeI2cWrite ? 'W' :
            last->operation == BridgeI2cRead  ? 'R' :
                                                'P',
            last->address,
            status_name(last->status));
    }
    snprintf(
        line,
        sizeof(line),
        "%s %lu kHz",
        st->engine == BridgeEngineHw ? "HW" : "BB",
        bridge_speed_khz(st->engine, st->speed));
    draw_status_subtitle(canvas, line, transfer);

    draw_byte_counter(canvas, 36, "WR", "bytes", st->i2c_write_bytes);
    draw_byte_counter(canvas, 49, "RD", "bytes", st->i2c_read_bytes);

    canvas_set_font(canvas, FontSecondary);
    format_error_count(line, sizeof(line), "NACK", st->nacks);
    canvas_draw_str(canvas, 0, 62, line);
    format_error_count(line, sizeof(line), "ERR", st->bus_errors);
    canvas_draw_str_aligned(canvas, 128, 62, AlignRight, AlignBottom, line);
}

static void draw_status(Canvas* canvas, const BridgeState* st) {
    draw_link_header(canvas, st, st->console ? "UART console" : "I2C");

    if(st->console) {
        char line[24];
        const char* mode = st->uart_baud_setting == BRIDGE_UART_BAUD_AUTO ? "Auto " : "";
        snprintf(line, sizeof(line), "%s%lu 8N1", mode, st->uart_baud);
        char lost[sizeof("Lost 9 999")] = "Bytes";
        if(st->uart_lost_bytes > 9999) {
            strlcpy(lost, "Lost>9 999", sizeof(lost));
        } else if(st->uart_lost_bytes) {
            char digits[sizeof("9 999")];
            const char* number =
                format_grouped_number(digits + sizeof(digits) - 1, st->uart_lost_bytes);
            snprintf(lost, sizeof(lost), "Lost %s", number);
        }
        draw_status_subtitle(canvas, line, lost);
        draw_byte_counter(canvas, 36, "TX", "Pin 16", st->uart_tx_bytes);
        draw_byte_counter(canvas, 49, "RX", "Pin 15", st->uart_rx_bytes);
    } else {
        draw_i2c_status(canvas, st);
    }

    canvas_set_font(canvas, FontSecondary);
    elements_button_center(canvas, "Menu");
}

static size_t menu_list(bool console, const MenuItem** items) {
    *items = console ? uart_menu : i2c_menu;
    return console ? COUNT_OF(uart_menu) : COUNT_OF(i2c_menu);
}

/** Position of the item in the list, 0 if this mode does not have it. */
static size_t menu_position(const MenuItem* items, size_t count, MenuItem item) {
    for(size_t i = 0; i < count; i++) {
        if(items[i] == item) return i;
    }
    return 0;
}

static const uint8_t arrow_left[] = {0x08, 0x0C, 0x0E, 0x0F, 0x0E, 0x0C, 0x08}; /* 4x7 */
static const uint8_t arrow_right[] = {0x01, 0x03, 0x07, 0x0F, 0x07, 0x03, 0x01}; /* 4x7 */

static void draw_menu(Canvas* canvas, const App* app, const BridgeState* st) {
    bool console = app->menu_console;
    MenuItem selected = app->menu_item;
    const MenuItem* items;
    size_t count = menu_list(console, &items);
    canvas_set_font(canvas, FontSecondary);

    for(size_t i = 0; i < count; i++) {
        int32_t y = 2 + i * 10;
        bool current = items[i] == selected;
        const char* label = "";
        const char* value = NULL; /* of a setting */
        bool opens = false; /* leads to another screen */
        char speed[24];

        switch(items[i]) {
        case MenuSigmaStar:
            label = "Start SigmaStar ISP";
            opens = true;
            break;
        case MenuMode:
            label = console ? "Switch to I2C" : "Switch to UART console";
            break;
        case MenuEngine:
            label = "Engine";
            value = bridge_engine_name(st->engine);
            break;
        case MenuSpeed: {
            label = "Speed";
            uint32_t khz = bridge_speed_khz(st->engine, st->speed);
            /* 400 kHz needs stronger pull-ups than the internal ones. */
            bool pull_ups = current && st->engine == BridgeEngineHw && st->speed == 2;
            snprintf(speed, sizeof(speed), "%lu kHz%s", khz, pull_ups ? ", ext. PU" : "");
            value = speed;
            break;
        }
        case MenuBaud:
            label = "Baud rate";
            if(st->uart_baud_setting == BRIDGE_UART_BAUD_AUTO) {
                value = "Auto";
            } else {
                snprintf(speed, sizeof(speed), "%lu", st->uart_baud_setting);
                value = speed;
            }
            break;
        case MenuSignals:
            label = "Vibro & sound";
            value = app->signals_on ? "On" : "Off";
            break;
        case MenuWiring:
            label = "Wiring";
            opens = true;
            break;
        }

        if(current) {
            canvas_draw_rbox(canvas, 0, y, 128, 10, 1);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 4, y + 8, label);
        if(value && current) {
            int32_t left = 117 - canvas_string_width(canvas, value) - 7;
            canvas_draw_xbm(canvas, left, y + 1, 4, 7, arrow_left);
            canvas_draw_str_aligned(canvas, 117, y + 8, AlignRight, AlignBottom, value);
        } else if(value) {
            canvas_draw_str_aligned(canvas, 124, y + 8, AlignRight, AlignBottom, value);
        }
        if(opens || (value && current)) canvas_draw_xbm(canvas, 120, y + 1, 4, 7, arrow_right);
        canvas_set_color(canvas, ColorBlack);
    }
}

static void draw_wiring_row(
    Canvas* canvas, int32_t y, const char* signal, const char* pin, const char* detail) {
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, y, signal);
    canvas_draw_str_aligned(canvas, 126, y, AlignRight, AlignBottom, detail);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 52, y, pin);
}

static void draw_wiring(Canvas* canvas) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "Wiring");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, "3.3 V logic");
    canvas_draw_line(canvas, 2, 12, 125, 12);

    draw_wiring_row(canvas, 23, "Board TX", "15", "SDA / RX");
    draw_wiring_row(canvas, 33, "Board RX", "16", "SCL / TX");
    draw_wiring_row(canvas, 43, "GND", "18", "or 8, 11");

    canvas_draw_line(canvas, 2, 45, 125, 45);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 54, "400 kHz: 10k from 15 and");
    canvas_draw_str(canvas, 2, 62, "16 to 3V3 (pin 9)");
}

static bool isp_step_usual_nack(const BridgeState* st, size_t i) {
    return i == SS_STEP_45 && st->ss_status[i] == BRIDGE_ST_NACK;
}

/** "OK" if all `total` steps of a stage passed, else how many did. */
static void format_isp_stage_result(char* text, size_t size, unsigned passed, unsigned total) {
    if(passed == total) {
        snprintf(text, size, "OK");
    } else {
        snprintf(text, size, "%u/%u", passed, total);
    }
}

static void draw_isp_result_row(Canvas* canvas, int32_t y, const char* label, const char* value) {
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, y, label);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 126, y, AlignRight, AlignBottom, value);
}

static void draw_isp_failure(Canvas* canvas, const BridgeState* st) {
    char line[24];
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "ISP start failed");
    canvas_set_font(canvas, FontSecondary);
    snprintf(line, sizeof(line), "%lu ms", st->ss_duration_ms);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 2, 12, 125, 12);

    /* The flash ID read has its own row, so it does not count for the 0x49 stage. */
    unsigned debug_passed = 0;
    unsigned bridge_passed = 0;
    for(size_t i = 0; i < SS_STEP_COUNT; i++) {
        bool passed = st->ss_status[i] == BRIDGE_ST_OK;
        if(i < SS_STEP_BRIDGE) {
            debug_passed += passed;
        } else if(i != SS_STEP_ID) {
            bridge_passed += passed;
        }
    }
    /* The usual NACK alone does not fail the stage. */
    if(debug_passed == SS_STEP_BRIDGE - 1 && isp_step_usual_nack(st, SS_STEP_45)) {
        debug_passed = SS_STEP_BRIDGE;
    }
    format_isp_stage_result(line, sizeof(line), debug_passed, SS_STEP_BRIDGE);
    draw_isp_result_row(canvas, 23, "Debug port 0x59", line);
    format_isp_stage_result(line, sizeof(line), bridge_passed, SS_STEP_COUNT - SS_STEP_BRIDGE - 1);
    draw_isp_result_row(canvas, 34, "ISP bridge 0x49", line);
    if(st->ss_status[SS_STEP_ID] == BRIDGE_ST_OK) {
        snprintf(line, sizeof(line), "%02X %02X", st->ss_id[0], st->ss_id[1]);
    } else {
        snprintf(line, sizeof(line), "%s", status_name(st->ss_status[SS_STEP_ID]));
    }
    draw_isp_result_row(canvas, 45, "Flash ID", line);

    canvas_set_font(canvas, FontSecondary);
    elements_button_left(canvas, "Menu");
    elements_button_center(canvas, "Retry");
    elements_button_right(canvas, "Log");
}

/** The log opens with the first unexpected failure visible; without one, the flash ID read. */
static size_t isp_log_start(const BridgeState* st) {
    size_t step = SS_STEP_ID;
    for(size_t i = 0; i < SS_STEP_COUNT; i++) {
        if(st->ss_status[i] != BRIDGE_ST_OK && !isp_step_usual_nack(st, i)) {
            step = i;
            break;
        }
    }
    size_t first = step < ISP_LOG_ROWS ? 0 : step - (ISP_LOG_ROWS - 1);
    return MIN(first, (size_t)(SS_STEP_COUNT - ISP_LOG_ROWS));
}

/** Text commands are sent as uppercase letters. */
static bool isp_step_is_text(const BridgeSsStep* step) {
    for(size_t i = 0; i < step->len; i++) {
        if(step->data[i] < 'A' || step->data[i] > 'Z') return false;
    }
    return step->len > 1;
}

/** Address, direction and data; a read shows the received bytes, or their count if it failed. */
static void format_isp_step(char* text, size_t size, const BridgeState* st, size_t index) {
    const BridgeSsStep* step = bridge_ss_step(index);
    size_t used =
        snprintf(text, size, "%02X %c", step->addr, step->read_len ? 'R' : 'W');
    const uint8_t* data = step->data;
    size_t len = step->len;

    if(step->read_len) {
        if(st->ss_status[index] != BRIDGE_ST_OK) {
            snprintf(text + used, size - used, " %u", step->read_len);
            return;
        }
        data = index == SS_STEP_ID ? st->ss_id : &st->ss_reg;
        len = step->read_len;
    } else if(isp_step_is_text(step)) {
        snprintf(text + used, size - used, " \"%.*s\"", (int)len, (const char*)data);
        return;
    } else if(len > 3) {
        /* Too long for the row: the first bytes and the length. */
        snprintf(text + used, size - used, " %02X %02X.. (%u)", data[0], data[1], step->len);
        return;
    }
    for(size_t i = 0; i < len; i++) {
        used += snprintf(text + used, size - used, " %02X", data[i]);
    }
}

static void draw_isp_log(Canvas* canvas, const BridgeState* st, size_t first) {
    char line[24];
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "ISP log");
    canvas_set_font(canvas, FontSecondary);
    snprintf(
        line,
        sizeof(line),
        "%u-%u of %u",
        (unsigned)first + 1,
        (unsigned)first + ISP_LOG_ROWS,
        SS_STEP_COUNT);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 2, 12, 125, 12);

    for(size_t row = 0; row < ISP_LOG_ROWS; row++) {
        size_t i = first + row;
        int32_t y = 22 + row * 10;
        format_isp_step(line, sizeof(line), st, i);
        canvas_draw_str(canvas, 2, y, line);
        canvas_draw_str_aligned(
            canvas,
            121,
            y,
            AlignRight,
            AlignBottom,
            isp_step_usual_nack(st, i) ? "NACK (usual)" : status_name(st->ss_status[i]));
    }

    /* Scrollbar: a 49 px track with a thumb for the visible rows. */
    canvas_draw_box(canvas, 126, 15, 1, 49);
    canvas_draw_box(canvas, 125, 15 + first * 35 / (SS_STEP_COUNT - ISP_LOG_ROWS), 3, 14);
}

static void draw_isp_title(Canvas* canvas, const char* step, const char* title) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, "SigmaStar ISP");
    canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignBottom, title);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, step);
    canvas_draw_line(canvas, 2, 12, 125, 12);
}

static void format_wait_time(char* text, size_t size, uint32_t ms) {
    uint32_t s = ms / 1000;
    if(s < 10) {
        snprintf(text, size, "%lu.%lu s", s, ms % 1000 / 100);
    } else if(s < 60) {
        snprintf(text, size, "%lu s", s);
    } else if(s < 3600) {
        snprintf(text, size, "%lu:%02lu", s / 60, s % 60);
    } else {
        snprintf(text, size, "%lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60);
    }
}

static void
    draw_isp_step(Canvas* canvas, const BridgeState* st, IspStage stage, uint32_t step1_tick) {
    if(stage == IspStagePowerOff) {
        draw_isp_title(canvas, "Step 1/2", "Turn board power OFF");
        canvas_draw_str_aligned(
            canvas,
            64,
            41,
            AlignCenter,
            AlignBottom,
            st->ss_answering ? "0x49 still answers" : "Checking 0x49");
        /* Without a board, noise on SDA may read as ACK: step 2 and its hint are never reached. */
        if(st->ss_answering &&
           furi_get_tick() - step1_tick >= furi_ms_to_ticks(ISP_WIRING_HINT_MS)) {
            canvas_draw_str_aligned(
                canvas, 64, 50, AlignCenter, AlignBottom, "Already off? Check wiring");
        }
    } else if(st->ss_starting) {
        /* The sequence cannot be cancelled: no button. */
        draw_isp_title(canvas, "Step 2/2", "Starting ISP");
        canvas_draw_str_aligned(canvas, 64, 41, AlignCenter, AlignBottom, "Board detected");
        return;
    } else {
        char wait[sizeof("1193:02:47")];
        uint32_t ms = st->ss_silent_ms - SS_SILENCE_MS;
        format_wait_time(wait, sizeof(wait), ms);
        draw_isp_title(canvas, "Step 2/2", "Turn board power ON");
        canvas_draw_str(canvas, 2, 41, "Waiting for 0x49");
        canvas_draw_str_aligned(canvas, 126, 41, AlignRight, AlignBottom, wait);
        if(ms >= ISP_WIRING_HINT_MS) {
            canvas_draw_str_aligned(
                canvas, 64, 50, AlignCenter, AlignBottom, "No answer? Check wiring");
        }
    }
    elements_button_left(canvas, "Cancel");
}

static void draw_isp_ready(Canvas* canvas, const BridgeState* st) {
    char line[24];
    draw_isp_title(canvas, "Done", "ISP ready");
    snprintf(line, sizeof(line), "Flash ID %02X %02X", st->ss_id[0], st->ss_id[1]);
    canvas_draw_str_aligned(canvas, 64, 41, AlignCenter, AlignBottom, line);
    canvas_draw_str_aligned(canvas, 64, 50, AlignCenter, AlignBottom, "Run microsnander on host");
    elements_button_center(canvas, "OK");
}

static void draw_dialog(Canvas* canvas, const Dialog* dialog) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 12, AlignCenter, AlignBottom, dialog->title);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignBottom, dialog->text[0]);
    canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignBottom, dialog->text[1]);
    if(dialog->confirm) {
        elements_button_left(canvas, "Stay");
        elements_button_right(canvas, dialog->confirm);
    } else {
        elements_button_center(canvas, "OK");
    }
}

static void draw_callback(Canvas* canvas, void* context) {
    App* app = context;
    BridgeState st;
    bridge_get_state(app->bridge, &st);

    canvas_clear(canvas);
    switch(app->screen) {
    case ScreenStatus:
        draw_status(canvas, &st);
        break;
    case ScreenMenu:
        draw_menu(canvas, app, &st);
        break;
    case ScreenWiring:
        draw_wiring(canvas);
        break;
    case ScreenSigmaStar:
    case ScreenSigmaStarLog: {
        IspStage stage = isp_stage(&st, app->ss_attempt);
        if(stage <= IspStagePowerOn) {
            draw_isp_step(canvas, &st, stage, app->step1_tick);
        } else if(stage == IspStageTakenOver) {
            draw_dialog(canvas, &isp_cancelled);
        } else if(st.ss_phase == SsPhaseIdle) {
            draw_status(canvas, &st);
        } else if(stage == IspStageReady) {
            draw_isp_ready(canvas, &st);
        } else if(app->screen == ScreenSigmaStarLog) {
            draw_isp_log(canvas, &st, app->log_first);
        } else {
            draw_isp_failure(canvas, &st);
        }
        break;
    }
    case ScreenDialog:
        draw_dialog(canvas, app->dialog);
        break;
    }
}

static void input_callback(InputEvent* input, void* context) {
    App* app = context;
    AppEvent event = {.type = AppEventInput, .input = *input};
    furi_message_queue_put(app->queue, &event, FuriWaitForever);
}

static void exit_callback(void* context) {
    App* app = context;
    AppEvent event = {.type = AppEventExit};
    furi_message_queue_put(app->queue, &event, FuriWaitForever);
}

static void show_dialog(App* app, const Dialog* dialog) {
    app->dialog = dialog;
    app->dialog_origin = app->screen;
    app->dialog_pressed = false;
    app->screen = ScreenDialog;
}

/** Returns false when the app should exit. */
static bool run_action(App* app, Action action) {
    switch(action) {
    case ActionExit:
        return false;
    case ActionSwitchToUart:
    case ActionSwitchToI2c:
        bridge_set_console(app->bridge, action == ActionSwitchToUart);
        app->screen = ScreenStatus;
        break;
    case ActionStartIsp:
        app->ss_attempt = bridge_ss_arm(app->bridge);
        app->isp_stage = IspStagePowerOff;
        app->step1_tick = furi_get_tick();
        app->screen = ScreenSigmaStar;
        break;
    }
    return true;
}

/** Runs the action at once, or asks first while the host is using the bridge. */
static bool request_action(App* app, const BridgeState* st, Action action) {
    bool console = app->menu_console; /* the mode `action` was chosen for */
    bool active = console ? st->usb_connected && st->usb_port_open :
                            st->i2c_last.operation != BridgeI2cNone &&
                                furi_get_tick() - st->i2c_last.tick <
                                    furi_ms_to_ticks(HOST_ACTIVE_MS);
    if(!active) return run_action(app, action);
    show_dialog(app, console ? &confirm_uart[action] : &confirm_i2c[action]);
    return true;
}

/** Returns false when the app should exit. */
static bool handle_input(App* app, const InputEvent* input) {
    if(input->type == InputTypePress) app->dialog_pressed = true;
    if(input->type != InputTypeShort && input->type != InputTypeRepeat) return true;
    InputKey key = input->key;
    BridgeState st;
    bridge_get_state(app->bridge, &st);

    switch(app->screen) {
    case ScreenStatus:
        if(key == InputKeyBack) return request_action(app, &st, ActionExit);
        if(key == InputKeyOk) app->screen = ScreenMenu;
        break;

    case ScreenMenu: {
        const MenuItem* items;
        size_t count = menu_list(app->menu_console, &items);
        size_t position = menu_position(items, count, app->menu_item);
        bool change = key == InputKeyLeft || key == InputKeyRight;
        bool run = key == InputKeyOk && input->type == InputTypeShort;

        if(key == InputKeyBack) {
            app->screen = ScreenStatus;
        } else if(key == InputKeyUp) {
            app->menu_item = items[(position + count - 1) % count];
        } else if(key == InputKeyDown) {
            app->menu_item = items[(position + 1) % count];
        } else if(app->menu_item == MenuEngine && change) {
            bridge_set_engine(
                app->bridge,
                st.engine == BridgeEngineBitbang ? BridgeEngineHw : BridgeEngineBitbang);
        } else if(app->menu_item == MenuSpeed && change) {
            uint8_t step = key == InputKeyRight ? 1 : BRIDGE_SPEED_COUNT - 1;
            bridge_set_speed(app->bridge, (st.speed + step) % BRIDGE_SPEED_COUNT);
        } else if(app->menu_item == MenuBaud && change) {
            size_t i = 0;
            while(uart_bauds[i] != st.uart_baud_setting) i++;
            i += key == InputKeyRight ? 1 : COUNT_OF(uart_bauds) - 1;
            bridge_set_uart_baud(app->bridge, uart_bauds[i % COUNT_OF(uart_bauds)]);
        } else if(app->menu_item == MenuSignals && change) {
            app->signals_on = !app->signals_on;
        } else if(app->menu_item == MenuSigmaStar && run) {
            return request_action(app, &st, ActionStartIsp);
        } else if(app->menu_item == MenuMode && run) {
            return request_action(
                app, &st, app->menu_console ? ActionSwitchToI2c : ActionSwitchToUart);
        } else if(app->menu_item == MenuWiring && run) {
            app->screen = ScreenWiring;
        }
        break;
    }

    case ScreenWiring:
        if(key == InputKeyBack) app->screen = ScreenMenu;
        break;

    case ScreenSigmaStar: {
        IspStage stage = isp_stage(&st, app->ss_attempt);
        if(stage > IspStagePowerOn && stage != app->isp_stage) {
            break; /* the main loop shows the result first */
        } else if(stage == IspStageReady) {
            if(input->type == InputTypeShort && app->dialog_pressed &&
               (key == InputKeyOk || key == InputKeyBack)) {
                app->screen = ScreenStatus;
            }
        } else if(key == InputKeyBack || key == InputKeyLeft) {
            bridge_ss_cancel(app->bridge);
            app->screen = ScreenMenu;
        } else if(st.ss_attempt == app->ss_attempt && st.ss_phase == SsPhaseFailed) {
            if(key == InputKeyOk) return request_action(app, &st, ActionStartIsp);
            if(key == InputKeyRight) {
                app->log_first = isp_log_start(&st);
                app->screen = ScreenSigmaStarLog;
            }
        }
        break;
    }

    case ScreenSigmaStarLog:
        if(key == InputKeyBack || key == InputKeyLeft) {
            app->screen = ScreenSigmaStar;
        } else if(key == InputKeyUp && app->log_first > 0) {
            app->log_first--;
        } else if(key == InputKeyDown && app->log_first < SS_STEP_COUNT - ISP_LOG_ROWS) {
            app->log_first++;
        }
        break;

    case ScreenDialog:
        if(input->type != InputTypeShort || !app->dialog_pressed) break;
        if(!app->dialog->confirm) {
            if(key == InputKeyOk || key == InputKeyBack) app->screen = ScreenStatus;
        } else if(key == InputKeyRight) {
            return run_action(app, app->dialog->action);
        } else if(key == InputKeyLeft || key == InputKeyBack) {
            app->screen = app->dialog_origin;
        }
        break;
    }
    return true;
}

/** Signals step 2 and the result: the user looks at the board, not at the screen. Only queues the
 * messages; the notification service plays them and applies the user's settings. With "Vibro &
 * sound" off only the LED shows the result. */
static void signal_isp_stage(App* app, IspStage stage, NotificationApp* notification) {
    if(stage == app->isp_stage) return;
    bool waited = app->isp_stage <= IspStagePowerOn; /* the attempt had no result yet */
    app->isp_stage = stage;
    app->dialog_pressed = false;
    if(stage == IspStagePowerOff) app->step1_tick = furi_get_tick();
    bool on = app->signals_on;
    if(stage == IspStagePowerOn) {
        if(on) notification_message(notification, &sequence_single_vibro);
    } else if(stage == IspStageReady && waited) {
        notification_message(notification, on ? &sequence_success : &led_success);
    } else if(stage == IspStageFailed && waited) {
        notification_message(notification, on ? &sequence_error : &led_error);
    }
}

/** On without an SD card and with a missing or damaged file. */
static bool load_signals_on(void) {
    uint8_t on;
    return !saved_struct_load(SETTINGS_PATH, &on, sizeof(on), SETTINGS_MAGIC, SETTINGS_VERSION) ||
           on;
}

static void save_signals_on(bool signals_on) {
    uint8_t on = signals_on;
    saved_struct_save(SETTINGS_PATH, &on, sizeof(on), SETTINGS_MAGIC, SETTINGS_VERSION);
}

int32_t microsnander_app(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    app->screen = ScreenStatus;
    app->menu_item = MenuSigmaStar;
    app->menu_console = false;
    bool signals_loaded = load_signals_on();
    app->signals_on = signals_loaded;
    app->ss_attempt = 0;
    app->log_first = 0;
    app->isp_stage = IspStagePowerOff;
    app->step1_tick = 0;
    app->dialog = NULL;
    app->uart_failures = 0;
    app->queue = furi_message_queue_alloc(8, sizeof(AppEvent));
    app->bridge = bridge_start(exit_callback, app);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_callback, app);
    view_port_input_callback_set(app->view_port, input_callback, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    NotificationApp* notification = furi_record_open(RECORD_NOTIFICATION);
    Power* power = furi_record_open(RECORD_POWER);

    bool running = true;
    bool backlight_forced = false;
    while(running) {
        PowerInfo power_info;
        power_get_info(power, &power_info);
        /* Physical USB power stays present when CDC re-enumerates between modes. */
        bool usb_power = power_info.voltage_vbus > 0.0f && !power_info.is_otg_enabled;
        if(usb_power != backlight_forced) {
            notification_message(
                notification,
                usb_power ? &sequence_display_backlight_enforce_on :
                            &sequence_display_backlight_enforce_auto);
            backlight_forced = usb_power;
        }

        AppEvent event;
        if(furi_message_queue_get(app->queue, &event, 200) == FuriStatusOk) {
            if(event.type == AppEventExit) {
                running = false;
            } else {
                running = handle_input(app, &event.input);
            }
        }
        BridgeState st;
        bridge_get_state(app->bridge, &st);
        if(app->screen == ScreenSigmaStar || app->screen == ScreenSigmaStarLog) {
            signal_isp_stage(app, isp_stage(&st, app->ss_attempt), notification);
            if(st.ss_attempt == app->ss_attempt) {
                if(st.ss_phase == SsPhaseTakenOver) {
                    show_dialog(app, &isp_cancelled);
                } else if(st.ss_phase == SsPhaseIdle) {
                    app->screen = ScreenStatus;
                }
            }
        } else if(app->screen != ScreenDialog && st.uart_failures != app->uart_failures) {
            app->uart_failures = st.uart_failures;
            show_dialog(app, &uart_unavailable);
        }
        /* The host has switched the app to I2C: a question about the UART console is out of date. */
        if(app->screen == ScreenDialog && app->dialog->confirm && app->menu_console &&
           !st.console) {
            app->screen = ScreenStatus;
        }
        const MenuItem* items;
        size_t count = menu_list(st.console, &items);
        app->menu_item = items[menu_position(items, count, app->menu_item)];
        app->menu_console = st.console;
        view_port_update(app->view_port);
    }

    if(backlight_forced) {
        notification_message_block(notification, &sequence_display_backlight_enforce_auto);
    }
    /* Written once at most, and only for a changed value: no needless SD writes. */
    if(app->signals_on != signals_loaded) save_signals_on(app->signals_on);
    furi_record_close(RECORD_POWER);
    furi_record_close(RECORD_NOTIFICATION);
    gui_remove_view_port(app->gui, app->view_port);
    furi_record_close(RECORD_GUI);
    view_port_free(app->view_port);

    bridge_stop(app->bridge);
    furi_message_queue_free(app->queue);
    free(app);
    return 0;
}
