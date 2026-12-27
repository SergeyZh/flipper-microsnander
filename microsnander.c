#include "bridge.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <power/power_service/power.h>

typedef enum {
    ScreenStatus,
    ScreenMenu,
    ScreenSigmaStar,
} Screen;

typedef enum {
    MenuEngine,
    MenuSpeed,
    MenuSigmaStar,
    MenuMode,
    MenuCount,
} MenuItem;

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
    volatile uint8_t menu_index;
    volatile uint32_t ss_attempt;
} App;

static const char* st_name(uint8_t status) {
    switch(status) {
    case BRIDGE_ST_OK:
        return "ok";
    case BRIDGE_ST_NACK:
        return "NACK";
    default:
        return "ERR";
    }
}

static void draw_byte_counter(
    Canvas* canvas, int32_t y, const char* label, const char* detail, uint64_t bytes) {
    char text[sizeof("18 446 744 073 709 551 615")];
    char* end = text + sizeof(text) - 1;
    char* digits = end;
    *digits = '\0';
    size_t group = 0;
    do {
        *--digits = (char)('0' + bytes % 10);
        bytes /= 10;
        if(bytes && ++group == 3) {
            *--digits = ' ';
            group = 0;
        }
    } while(bytes);

    const int32_t left = 0;
    const int32_t right = 128;
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, left, y, label);
    int32_t label_end = left + canvas_string_width(canvas, label);
    if(detail) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, label_end + 1, y, detail);
        label_end += 1 + canvas_string_width(canvas, detail);
    }
    uint16_t column_width = right - label_end - 2;

    canvas_set_font(canvas, FontPrimary);
    if(canvas_string_width(canvas, digits) > column_width) {
        canvas_set_font(canvas, FontSecondary);
    }
    if(canvas_string_width(canvas, digits) <= column_width) {
        canvas_draw_str_aligned(canvas, right, y, AlignRight, AlignBottom, digits);
        return;
    }

    /* Compact 3×7 digits keep the entire 64-bit total in the right column. */
    static const uint8_t glyphs[][7] = {
        {7, 5, 5, 5, 5, 5, 7}, /* 0 */
        {2, 3, 2, 2, 2, 2, 3}, /* 1 */
        {7, 4, 4, 7, 1, 1, 7}, /* 2 */
        {7, 4, 4, 7, 4, 4, 7}, /* 3 */
        {5, 5, 5, 7, 4, 4, 4}, /* 4 */
        {7, 1, 1, 7, 4, 4, 7}, /* 5 */
        {7, 1, 1, 7, 5, 5, 7}, /* 6 */
        {7, 4, 4, 2, 2, 1, 1}, /* 7 */
        {7, 5, 5, 7, 5, 5, 7}, /* 8 */
        {7, 5, 5, 7, 4, 4, 7}, /* 9 */
    };
    int32_t x = right + 1;
    while(end != digits) {
        char digit = *--end;
        if(digit == ' ') {
            x--;
        } else {
            uint8_t width = digit == '1' ? 2 : 3;
            x -= width + 1;
            canvas_draw_xbm(canvas, x, y - 7, width, 7, glyphs[digit - '0']);
        }
    }
}

static void draw_i2c_status(Canvas* canvas, const BridgeState* st) {
    char line[40];
    const BridgeI2cTransfer* last = &st->i2c_last;
    bool active = last->operation != BridgeI2cNone &&
                  furi_get_tick() - last->tick < furi_ms_to_ticks(600);
    canvas_draw_str(canvas, 24, 9, active ? "Active" : "Idle");
    snprintf(
        line,
        sizeof(line),
        "%s, %lu kHz",
        bridge_engine_name(st->engine),
        bridge_speed_khz(st->engine, st->speed));
    canvas_draw_str(canvas, 2, 20, line);
    canvas_draw_str_aligned(canvas, 128, 20, AlignRight, AlignBottom, "Bytes");
    canvas_draw_line(canvas, 2, 24, 125, 24);

    draw_byte_counter(canvas, 34, "WRITE", NULL, st->i2c_write_bytes);
    draw_byte_counter(canvas, 43, "READ", NULL, st->i2c_read_bytes);
    canvas_set_font(canvas, FontSecondary);

    if(st->uart_busy && !active) {
        canvas_draw_str(canvas, 2, 52, "UART pins busy");
    } else if(last->operation == BridgeI2cNone) {
        canvas_draw_str(canvas, 2, 52, "SDA 15 / SCL 16");
    } else {
        const char* result = last->status == BRIDGE_ST_OK     ? "OK" :
                             last->status == BRIDGE_ST_NACK ? "NACK" :
                                                               "BUS ERR";
        if(last->operation == BridgeI2cProbe) {
            snprintf(line, sizeof(line), "Probe 0x%02X  %s", last->address, result);
        } else {
            snprintf(
                line,
                sizeof(line),
                "%c 0x%02X  %uB  %s",
                last->operation == BridgeI2cWrite ? 'W' : 'R',
                last->address,
                last->length,
                result);
        }
        canvas_draw_str(canvas, 2, 52, line);
    }
    if(st->isp_started) canvas_draw_str_aligned(canvas, 128, 52, AlignRight, AlignBottom, "ISP OK");

    snprintf(line, sizeof(line), "NACK %lu%s", MIN(st->nacks, 999UL), st->nacks > 999 ? "+" : "");
    canvas_draw_str(canvas, 0, 63, line);
    snprintf(
        line, sizeof(line), "ERR %lu%s", MIN(st->bus_errors, 999UL), st->bus_errors > 999 ? "+" : "");
    canvas_draw_str_aligned(canvas, 128, 63, AlignRight, AlignBottom, line);
}

static void draw_status(Canvas* canvas, const BridgeState* st) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 9, st->console ? "UART console" : "I2C");
    canvas_set_font(canvas, FontSecondary);
    const char* usb = !st->usb_connected ? "USB: off" : st->usb_port_open ? "USB: open" : "USB: on";
    canvas_draw_str_aligned(canvas, 128, 9, AlignRight, AlignBottom, usb);

    if(st->console) {
        char line[24];
        snprintf(line, sizeof(line), "%lu 8N1", BRIDGE_UART_BAUD);
        canvas_draw_str(canvas, 2, 20, line);
        canvas_draw_str_aligned(canvas, 128, 20, AlignRight, AlignBottom, "Bytes");
        canvas_draw_line(canvas, 2, 24, 125, 24);
        draw_byte_counter(canvas, 36, "TX:", "Pin 16", st->uart_tx_bytes);
        draw_byte_counter(canvas, 50, "RX:", "Pin 15", st->uart_rx_bytes);
    } else {
        draw_i2c_status(canvas, st);
    }

    canvas_set_font(canvas, FontSecondary);
    elements_button_center(canvas, "Menu");
}

static void draw_menu(Canvas* canvas, const BridgeState* st, uint8_t index) {
    char engine[32];
    char speed[32];

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 0, 9, "microsnander: menu");
    canvas_set_font(canvas, FontSecondary);

    snprintf(engine, sizeof(engine), "Engine: < %s >", bridge_engine_name(st->engine));
    snprintf(
        speed, sizeof(speed), "Speed: < %lu kHz >", bridge_speed_khz(st->engine, st->speed));
    const char* items[MenuCount] = {
        engine,
        speed,
        "SigmaStar: start at power-on",
        st->console ? "Mode: < UART >" : "Mode: < I2C >",
    };
    for(uint8_t i = 0; i < MenuCount; i++) {
        uint8_t y = 13 + i * 11;
        if(i == index) {
            canvas_draw_box(canvas, 0, y, 128, 11);
            canvas_set_color(canvas, ColorWhite);
        }
        canvas_draw_str(canvas, 2, y + 9, items[i]);
        canvas_set_color(canvas, ColorBlack);
    }
    canvas_draw_str(canvas, 0, 62, "Back: status");
}

static void draw_sigmastar(Canvas* canvas, const BridgeState* st) {
    char line[48];

    if(st->ss_phase == SsPhaseWaiting) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 0, 9, "SigmaStar start");
        canvas_set_font(canvas, FontSecondary);
        snprintf(
            line,
            sizeof(line),
            "Bit-bang %lu kHz, %lu polls/s",
            bridge_speed_khz(BridgeEngineBitbang, st->speed),
            st->ss_polls_per_s);
        canvas_draw_str(canvas, 0, 19, line);
        if(st->ss_answering) {
            canvas_draw_str(canvas, 0, 29, "0x49: answering");
        } else {
            snprintf(
                line,
                sizeof(line),
                "0x49: silent %lu.%lu s",
                st->ss_silent_ms / 1000,
                st->ss_silent_ms % 1000 / 100);
            canvas_draw_str(canvas, 0, 29, line);
        }
        bool ready = !st->ss_answering && st->ss_silent_ms >= 300;
        canvas_draw_str(
            canvas, 0, 39, ready ? "Power the board ON now" : "Power the board OFF first");
        canvas_draw_str(canvas, 0, 49, "Board TX->15 RX->16 GND");
        canvas_draw_str(canvas, 0, 62, "Back: cancel");
        return;
    }

    const uint8_t* s = st->ss_status;
    uint8_t cmds_ok = 0;
    for(uint8_t i = 1; i <= 7; i++) {
        if(s[i] == BRIDGE_ST_OK) cmds_ok++;
    }

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 0, 9, "SigmaStar: start failed");
    canvas_set_font(canvas, FontSecondary);

    snprintf(line, sizeof(line), "59: SERDB %s  cmds %u/7 ok", st_name(s[0]), cmds_ok);
    canvas_draw_str(canvas, 0, 19, line);
    snprintf(
        line,
        sizeof(line),
        "59: w %s %s rd %s:%02X",
        st_name(s[8]),
        st_name(s[9]),
        st_name(s[10]),
        st->ss_reg);
    canvas_draw_str(canvas, 0, 28, line);
    snprintf(line, sizeof(line), "59: 34 %s  45 %s", st_name(s[11]), st_name(s[12]));
    canvas_draw_str(canvas, 0, 37, line);
    snprintf(
        line,
        sizeof(line),
        "49: MSTAR %s  9F %s %s",
        st_name(s[13]),
        st_name(s[14]),
        st_name(s[15]));
    canvas_draw_str(canvas, 0, 46, line);
    if(s[16] == BRIDGE_ST_OK) {
        snprintf(
            line,
            sizeof(line),
            "ID: %02X %02X  (%lu ms)",
            st->ss_id[0],
            st->ss_id[1],
            st->ss_duration_ms);
    } else {
        snprintf(line, sizeof(line), "ID: read %s  (%lu ms)", st_name(s[16]), st->ss_duration_ms);
    }
    canvas_draw_str(canvas, 0, 55, line);
    canvas_draw_str(canvas, 0, 64, "OK: again  Back: menu");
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
        draw_menu(canvas, &st, app->menu_index);
        break;
    case ScreenSigmaStar:
        if(st.ss_attempt != app->ss_attempt) {
            canvas_set_font(canvas, FontPrimary);
            canvas_draw_str(canvas, 0, 9, "SigmaStar start");
            canvas_set_font(canvas, FontSecondary);
            canvas_draw_str(canvas, 0, 20, "Preparing I2C...");
        } else if(st.ss_phase == SsPhaseReady) {
            draw_status(canvas, &st);
        } else {
            draw_sigmastar(canvas, &st);
        }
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

/** Returns false when the app should exit. */
static bool handle_input(App* app, const InputEvent* input) {
    if(input->type != InputTypeShort && input->type != InputTypeRepeat) return true;
    InputKey key = input->key;
    BridgeState st;
    bridge_get_state(app->bridge, &st);

    switch(app->screen) {
    case ScreenStatus:
        if(key == InputKeyBack) return false;
        if(key == InputKeyOk) app->screen = ScreenMenu;
        break;

    case ScreenMenu:
        if(key == InputKeyBack) {
            app->screen = ScreenStatus;
        } else if(key == InputKeyUp) {
            app->menu_index = (app->menu_index + MenuCount - 1) % MenuCount;
        } else if(key == InputKeyDown) {
            app->menu_index = (app->menu_index + 1) % MenuCount;
        } else if(app->menu_index == MenuEngine) {
            if(key == InputKeyLeft || key == InputKeyRight || key == InputKeyOk) {
                bridge_set_engine(
                    app->bridge,
                    st.engine == BridgeEngineBitbang ? BridgeEngineHw : BridgeEngineBitbang);
            }
        } else if(app->menu_index == MenuSpeed) {
            if(key == InputKeyLeft) {
                bridge_set_speed(
                    app->bridge, (st.speed + BRIDGE_SPEED_COUNT - 1) % BRIDGE_SPEED_COUNT);
            } else if(key == InputKeyRight || key == InputKeyOk) {
                bridge_set_speed(app->bridge, (st.speed + 1) % BRIDGE_SPEED_COUNT);
            }
        } else if(app->menu_index == MenuSigmaStar && key == InputKeyOk) {
            app->ss_attempt = bridge_ss_arm(app->bridge);
            app->screen = ScreenSigmaStar;
        } else if(app->menu_index == MenuMode && input->type == InputTypeShort) {
            if(key == InputKeyLeft || key == InputKeyRight || key == InputKeyOk) {
                bridge_set_console(app->bridge, !st.console);
                app->screen = ScreenStatus;
            }
        }
        break;

    case ScreenSigmaStar:
        if(key == InputKeyBack) {
            bridge_ss_cancel(app->bridge);
            app->screen = ScreenMenu;
        } else if(key == InputKeyOk && st.ss_attempt == app->ss_attempt &&
                  st.ss_phase == SsPhaseFailed) {
            app->ss_attempt = bridge_ss_arm(app->bridge);
        }
        break;
    }
    return true;
}

int32_t microsnander_app(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    app->screen = ScreenStatus;
    app->menu_index = 0;
    app->ss_attempt = 0;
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
        if(app->screen == ScreenSigmaStar) {
            BridgeState st;
            bridge_get_state(app->bridge, &st);
            if(st.ss_attempt == app->ss_attempt && st.ss_phase == SsPhaseReady) {
                app->screen = ScreenStatus;
            }
        }
        view_port_update(app->view_port);
    }

    if(backlight_forced) {
        notification_message_block(notification, &sequence_display_backlight_enforce_auto);
    }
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
