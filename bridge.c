#include "bridge.h"

#include <furi_hal.h>
#include <furi_hal_usb_cdc.h>
#include <cli/cli_vcp.h>
#include <stm32wbxx_ll_i2c.h>
#include <stm32wbxx_ll_lpuart.h>
#include <stm32wbxx_ll_rcc.h>

#define TAG "I2cBridge"

/* CDC channel used for the protocol. 0 is the contract (PROTOCOL.md): the app takes it from the
 * CLI. Building with I2CB_CDC_CH=1 switches to the dual-CDC config and keeps the CLI on channel 0
 * (only for testing the app with the CLI at hand). */
#ifndef I2CB_CDC_CH
#define I2CB_CDC_CH 0
#endif

#define PROTO_VERSION  1
#define MAX_DATA       64
#define REQ_TIMEOUT_MS 100 /* a partial request older than this is dropped */
#define TX_TIMEOUT_MS  100
#define XFER_TIMEOUT_US 100000
#define RX_POLL_MS     50 /* reading the endpoint without an rx event, see bridge_worker */
#define UART_RX_BUFFER_SIZE 4096 /* 44 ms at 921600 baud */

#define CMD_HELLO 0x01
#define CMD_SPEED 0x02
#define CMD_WRITE 0x03
#define CMD_READ  0x04
#define CMD_STATE 0x05
#define CMD_EXIT  0x06 /* addition to protocol v1, see PROTOCOL.md */

/* SigmaStar start */
#define SS_BRIDGE_ADDR    0x49
#define SS_DEBUG_ADDR     0x59
#define SS_POLL_PERIOD_US 200
#define SS_XFER_TIMEOUT_US 20000

/* I2C3 runs from PCLK1 = 64 MHz (furi_hal_i2c_config.c, furi_hal_clock.c). The I2C handle keeps
 * the Flipper out of sleep (insomnia) while acquired, so the clock stays on the PLL. */
static const uint32_t i2c_timings[BRIDGE_SPEED_COUNT] = {
    /* 20 kHz: PRESC 15 (250 ns), SCLDEL 4, SDADEL 2, SCLH 0x5D (23.5 us), SCLL 0x63 (25 us) */
    0xF0425D63,
    /* 100 kHz and 400 kHz: the firmware's own values for 64 MHz (STM32CubeMX) */
    0x10707DBC,
    0x00602173,
};

/* Bit-bang: half of the clock period, as i2c-algo-bit's udelay (i2c-gpio's default 5 us is
 * ~100 kHz). The real clock is a bit slower: the pins rise through the ~40 kOhm pull-ups. */
static const uint32_t bb_half_us[BRIDGE_SPEED_COUNT] = {25, 10, 5};

static const uint32_t speed_khz[BridgeEngineCount][BRIDGE_SPEED_COUNT] = {
    [BridgeEngineBitbang] = {20, 50, 100},
    [BridgeEngineHw] = {20, 100, 400},
};

static const char* const engine_names[BridgeEngineCount] = {
    [BridgeEngineBitbang] = "Bit-bang",
    [BridgeEngineHw] = "Hardware",
};

#define BB_SCL                (&gpio_ext_pc0)
#define BB_SDA                (&gpio_ext_pc1)
#define BB_STRETCH_TIMEOUT_US 10000 /* how long SCL may stay low after release */

typedef enum {
    EvtStop = (1 << 0),
    EvtCdcRx = (1 << 1),
    EvtCdcTxDone = (1 << 2),
    EvtUsbState = (1 << 3),
    EvtSpeed = (1 << 4),
    EvtSsArm = (1 << 5),
    EvtSsCancel = (1 << 6),
    EvtEngine = (1 << 7),
    EvtMode = (1 << 8),
    EvtUartRx = (1 << 9),
    EvtUartBaud = (1 << 10),
} BridgeEvt;

#define EVT_ALL                                                                          \
    (EvtStop | EvtCdcRx | EvtCdcTxDone | EvtUsbState | EvtSpeed | EvtSsArm | EvtSsCancel | \
     EvtEngine | EvtMode | EvtUartRx | EvtUartBaud)

struct Bridge {
    FuriThread* thread;
    FuriMutex* mutex; /* guards st */
    BridgeState st;
    FuriSemaphore* tx_sem;
    volatile bool usb_connected;
    volatile bool usb_port_open;
    volatile uint8_t speed_req;
    volatile BridgeEngine engine_req;
    volatile bool console_req;
    volatile uint32_t ss_attempt_req;
    volatile uint32_t ss_cancel_req; /* attempt to cancel */
    volatile bool ss_starting;
    BridgeEngine active; /* engine the pins are set up for; BridgeEngineCount: no I2C engine */
    BridgeExitCallback exit_cb;
    void* exit_ctx;
    I2C_TypeDef* i2c;
    FuriHalSerialHandle* uart;
    FuriStreamBuffer* uart_rx;
    volatile uint64_t uart_rx_bytes; /* updated in the UART RX interrupt */
    volatile uint64_t uart_lost_bytes; /* the same, and by the worker; reset in the USB interrupt */
    volatile uint32_t uart_baud; /* in force */
    volatile uint32_t uart_baud_req; /* menu setting */
    volatile uint32_t host_baud; /* the host's last rate within the limits */
    volatile uint32_t usb_rx_baud; /* UART rate for the unread USB packet, 0: no packet */
    volatile bool usb_rx_first; /* the unread USB packet is the first one after opening the port */
    volatile bool usb_first; /* no packet has come since the port was opened or UART mode began */

    uint8_t rx[2 + 255];
    size_t rx_len;
    uint32_t rx_tick;
    uint8_t tx[3 + MAX_DATA];

    uint32_t ss_last_ack;
    uint32_t ss_polls;
    uint32_t ss_arm_tick;
    FuriHalCortexTimer ss_period; /* start of the next poll */
};

uint32_t bridge_speed_khz(BridgeEngine engine, uint8_t speed) {
    return (engine < BridgeEngineCount && speed < BRIDGE_SPEED_COUNT) ? speed_khz[engine][speed] :
                                                                        0;
}

const char* bridge_engine_name(BridgeEngine engine) {
    return engine < BridgeEngineCount ? engine_names[engine] : "?";
}

/* ---------------------------------------------------------------- Hardware I2C (I2C3) */

static void i2c_apply_speed(Bridge* b, uint8_t speed) {
    LL_I2C_Disable(b->i2c);
    LL_I2C_SetTiming(b->i2c, i2c_timings[speed]);
    LL_I2C_Enable(b->i2c);
}

static void i2c_reset(Bridge* b) {
    /* Software reset: PE = 0 for at least 3 APB clocks resets the state machine and flags */
    LL_I2C_Disable(b->i2c);
    while(LL_I2C_IsEnabled(b->i2c)) {
    }
    LL_I2C_Enable(b->i2c);
}

/** One I2C transaction: START, address, n bytes, STOP. n >= 1. The last byte read is NACKed. */
static uint8_t i2c_xfer(Bridge* b, uint8_t addr7, bool read, uint8_t* data, size_t n, uint32_t timeout_us) {
    I2C_TypeDef* i2c = b->i2c;
    FuriHalCortexTimer timer = furi_hal_cortex_timer_get(timeout_us);

    while(LL_I2C_IsActiveFlag_BUSY(i2c)) {
        if(furi_hal_cortex_timer_is_expired(timer)) {
            i2c_reset(b);
            return BRIDGE_ST_BUS_ERROR;
        }
    }

    i2c->ICR = I2C_ICR_NACKCF | I2C_ICR_STOPCF | I2C_ICR_BERRCF | I2C_ICR_ARLOCF | I2C_ICR_OVRCF;
    LL_I2C_HandleTransfer(
        i2c,
        addr7 << 1,
        LL_I2C_ADDRSLAVE_7BIT,
        n,
        LL_I2C_MODE_AUTOEND,
        read ? LL_I2C_GENERATE_START_READ : LL_I2C_GENERATE_START_WRITE);

    size_t i = 0;
    uint8_t status = BRIDGE_ST_OK;
    for(;;) {
        uint32_t isr = i2c->ISR;
        if(isr & (I2C_ISR_BERR | I2C_ISR_ARLO)) {
            status = BRIDGE_ST_BUS_ERROR;
            break;
        }
        if(read && (isr & I2C_ISR_RXNE)) {
            uint8_t byte = LL_I2C_ReceiveData8(i2c);
            if(i < n) data[i++] = byte;
            continue;
        }
        if(!read && (isr & I2C_ISR_TXIS)) {
            LL_I2C_TransmitData8(i2c, i < n ? data[i++] : 0xFF);
            continue;
        }
        if(isr & I2C_ISR_STOPF) {
            /* AUTOEND: STOP follows the last byte or a NACK */
            if(isr & I2C_ISR_NACKF) {
                status = BRIDGE_ST_NACK;
            } else if(i < n) {
                status = BRIDGE_ST_BUS_ERROR;
            }
            break;
        }
        if(furi_hal_cortex_timer_is_expired(timer)) {
            status = BRIDGE_ST_BUS_ERROR;
            break;
        }
    }

    if(status == BRIDGE_ST_BUS_ERROR) {
        i2c_reset(b);
    } else {
        i2c->ICR = I2C_ICR_NACKCF | I2C_ICR_STOPCF;
        i2c->ISR = I2C_ISR_TXE; /* flush TXDR after a NACK */
    }
    return status;
}

/* ---------------------------------------------------------------- Bit-bang I2C */

/* Modelled on Linux i2c-algo-bit: a line is driven low or released (open drain, internal
 * pull-ups), after releasing SCL the slave may hold it low (clock stretching), SDA is sampled
 * while SCL is high, and there are no arbitration or bus-busy checks. The lines change only at
 * the points below, so an interruption (an IRQ) just makes the current half-period longer. */

static inline void bb_sda(bool level) {
    furi_hal_gpio_write(BB_SDA, level);
}

/** Releases SCL, waits for it to go high, then holds it high for a half-period. */
static bool bb_scl_high(uint32_t half) {
    furi_hal_gpio_write(BB_SCL, true);
    if(!furi_hal_gpio_read(BB_SCL)) {
        FuriHalCortexTimer timer = furi_hal_cortex_timer_get(BB_STRETCH_TIMEOUT_US);
        while(!furi_hal_gpio_read(BB_SCL)) {
            if(furi_hal_cortex_timer_is_expired(timer)) return false;
        }
    }
    furi_delay_us(half);
    return true;
}

static void bb_scl_low(uint32_t half) {
    furi_hal_gpio_write(BB_SCL, false);
    furi_delay_us(half / 2);
}

/** Sends a byte. Returns 1 on ACK, 0 on NACK, -1 if SCL stayed low. */
static int bb_out(uint8_t byte, uint32_t half) {
    for(int i = 7; i >= 0; i--) {
        bb_sda((byte >> i) & 1);
        furi_delay_us((half + 1) / 2);
        if(!bb_scl_high(half)) return -1;
        bb_scl_low(half);
    }
    bb_sda(true);
    furi_delay_us((half + 1) / 2);
    if(!bb_scl_high(half)) return -1;
    int ack = !furi_hal_gpio_read(BB_SDA);
    bb_scl_low(half);
    return ack;
}

/** Reads a byte and ACKs or NACKs it. Returns false if SCL stayed low. */
static bool bb_in(uint8_t* byte, bool ack, uint32_t half) {
    uint8_t value = 0;
    bb_sda(true);
    furi_delay_us((half + 1) / 2);
    for(int i = 0; i < 8; i++) {
        if(!bb_scl_high(half)) return false;
        value = (value << 1) | (furi_hal_gpio_read(BB_SDA) ? 1 : 0);
        furi_hal_gpio_write(BB_SCL, false);
        furi_delay_us(i == 7 ? half / 2 : half);
    }
    *byte = value;
    if(ack) bb_sda(false);
    furi_delay_us((half + 1) / 2);
    if(!bb_scl_high(half)) return false;
    bb_scl_low(half);
    return true;
}

/** Same contract as i2c_xfer. Runs at the highest thread priority, so USB and GUI threads do not
 * stretch it (interrupts still can, by microseconds). */
static uint8_t bb_xfer(Bridge* b, uint8_t addr7, bool read, uint8_t* data, size_t n) {
    uint32_t half = bb_half_us[b->st.speed];
    FuriThreadPriority priority = furi_thread_get_current_priority();
    furi_thread_set_current_priority(FuriThreadPriorityHighest);

    /* START: SDA falls while SCL is high */
    bb_sda(false);
    furi_delay_us(half);
    bb_scl_low(half);

    uint8_t status = BRIDGE_ST_OK;
    int ack = bb_out((addr7 << 1) | (read ? 1 : 0), half);
    if(ack < 0) {
        status = BRIDGE_ST_BUS_ERROR;
    } else if(ack == 0) {
        status = BRIDGE_ST_NACK;
    } else if(read) {
        for(size_t i = 0; i < n; i++) {
            if(!bb_in(&data[i], i + 1 < n, half)) {
                status = BRIDGE_ST_BUS_ERROR;
                break;
            }
        }
    } else {
        for(size_t i = 0; i < n; i++) {
            ack = bb_out(data[i], half);
            if(ack <= 0) {
                status = ack < 0 ? BRIDGE_ST_BUS_ERROR : BRIDGE_ST_NACK;
                break;
            }
        }
    }

    /* STOP: SDA rises while SCL is high */
    bb_sda(false);
    furi_delay_us((half + 1) / 2);
    bb_scl_high(half);
    bb_sda(true);
    furi_delay_us(half);

    furi_thread_set_current_priority(priority);
    return status;
}

/* ---------------------------------------------------------------- Engine */

/** Sets the pins up for an engine: GPIO open drain for bit-bang, AltFn I2C3 for hardware. */
static void engine_activate(Bridge* b, BridgeEngine engine) {
    if(b->active == engine) return;
    if(engine == BridgeEngineBitbang) {
        LL_I2C_Disable(b->i2c);
        furi_hal_gpio_write(BB_SCL, true);
        furi_hal_gpio_write(BB_SDA, true);
        furi_hal_gpio_init(BB_SCL, GpioModeOutputOpenDrain, GpioPullUp, GpioSpeedLow);
        furi_hal_gpio_init(BB_SDA, GpioModeOutputOpenDrain, GpioPullUp, GpioSpeedLow);
    } else {
        furi_hal_gpio_init_ex(
            BB_SCL, GpioModeAltFunctionOpenDrain, GpioPullUp, GpioSpeedLow, GpioAltFn4I2C3);
        furi_hal_gpio_init_ex(
            BB_SDA, GpioModeAltFunctionOpenDrain, GpioPullUp, GpioSpeedLow, GpioAltFn4I2C3);
        i2c_apply_speed(b, b->st.speed);
    }
    b->active = engine;
    FURI_LOG_I(TAG, "engine %s", engine_names[engine]);
}

/** One transaction on the active engine. */
static uint8_t xfer(Bridge* b, uint8_t addr7, bool read, uint8_t* data, size_t n, uint32_t timeout_us) {
    if(b->active == BridgeEngineBitbang) return bb_xfer(b, addr7, read, data, n);
    return i2c_xfer(b, addr7, read, data, n, timeout_us);
}

/** Address probe: the address with the read bit, one byte read and NACKed, data dropped. */
static uint8_t probe(Bridge* b, uint8_t addr7, uint32_t timeout_us) {
    uint8_t dummy;
    return xfer(b, addr7, true, &dummy, 1, timeout_us);
}

/* ---------------------------------------------------------------- USB */

static void cdc_tx_done(void* context) {
    Bridge* b = context;
    furi_semaphore_release(b->tx_sem);
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtCdcTxDone);
}

/** The rate the UART should have now. */
static uint32_t uart_target_baud(const Bridge* b) {
    uint32_t setting = b->uart_baud_req;
    return setting == BRIDGE_UART_BAUD_AUTO ? b->host_baud : setting;
}

static void cdc_rx(void* context) {
    Bridge* b = context;
    /* The endpoint takes no other packet until this one is read. */
    b->usb_rx_baud = uart_target_baud(b);
    b->usb_rx_first = b->usb_first;
    b->usb_first = false;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtCdcRx);
}

static void cdc_state(void* context, CdcState state) {
    Bridge* b = context;
    b->usb_connected = (state == CdcStateConnected);
    if(!b->usb_connected) b->usb_port_open = false;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtUsbState);
}

static void cdc_ctrl_line(void* context, CdcCtrlLine lines) {
    Bridge* b = context;
    bool open = (lines & CdcCtrlLineDTR) != 0;
    FURI_CRITICAL_ENTER();
    if(open && !b->usb_port_open) {
        b->uart_lost_bytes = 0;
        b->usb_first = true;
    }
    b->usb_port_open = open;
    FURI_CRITICAL_EXIT();
}

static void cdc_config(void* context, struct usb_cdc_line_coding* config) {
    Bridge* b = context;
    uint32_t baud = config->dwDTERate;
    if(baud < BRIDGE_UART_BAUD_MIN || baud > BRIDGE_UART_BAUD_MAX) return;
    b->host_baud = baud;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtUartBaud);
}

static const CdcCallbacks cdc_callbacks = {
    .tx_ep_callback = cdc_tx_done,
    .rx_ep_callback = cdc_rx,
    .state_callback = cdc_state,
    .ctrl_line_callback = cdc_ctrl_line,
    .config_callback = cdc_config,
};

/** Returns how many bytes were sent: less than len if the host does not take them. */
static size_t usb_send(Bridge* b, uint8_t* data, size_t len) {
    size_t off = 0;
    while(off < len) {
        size_t chunk = MIN(len - off, (size_t)CDC_DATA_SZ);
        if(furi_semaphore_acquire(b->tx_sem, TX_TIMEOUT_MS) != FuriStatusOk) return off;
        furi_hal_cdc_send(I2CB_CDC_CH, data + off, chunk);
        off += chunk;
    }
    if(len % CDC_DATA_SZ == 0) {
        /* zero-length packet ends a transfer of whole packets */
        if(furi_semaphore_acquire(b->tx_sem, TX_TIMEOUT_MS) != FuriStatusOk) return off;
        furi_hal_cdc_send(I2CB_CDC_CH, data, 0);
    }
    return off;
}

/* ---------------------------------------------------------------- UART console */

static void uart_rx_callback(
    FuriHalSerialHandle* uart, FuriHalSerialRxEvent event, size_t available, void* context) {
    UNUSED(event);
    Bridge* b = context;
    uint8_t data[CDC_DATA_SZ];
    size_t received = 0;
    size_t lost = 0;
    while(available) {
        size_t len = furi_hal_serial_dma_rx(uart, data, MIN(available, sizeof(data)));
        if(!len) break;
        lost += len - furi_stream_buffer_send(b->uart_rx, data, len, 0);
        available -= len;
        received += len;
    }
    FURI_CRITICAL_ENTER();
    b->uart_rx_bytes += received;
    if(b->usb_port_open) b->uart_lost_bytes += lost;
    FURI_CRITICAL_EXIT();
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtUartRx);
}

/** Changes the rate of the running UART, after the bytes already written to it are sent. */
static void uart_set_baud(Bridge* b, uint32_t baud) {
    if(baud == b->uart_baud) return;
    furi_hal_serial_set_br(b->uart, baud);
    b->uart_baud = baud;
}

static bool uart_start(Bridge* b) {
    /* Keep the serial lease until app exit. The firmware may turn the pins back into an
     * expansion port or a logging UART on release. */
    if(!b->uart) b->uart = furi_hal_serial_control_acquire(FuriHalSerialIdLpuart);
    if(!b->uart) return false;

    LL_I2C_Disable(b->i2c);
    b->active = BridgeEngineCount;
    furi_hal_bus_enable(FuriHalBusLPUART1);
    /* After a sleep the firmware takes the port for enabled, and resume below would do nothing. */
    furi_hal_serial_suspend(b->uart);
    LL_RCC_SetLPUARTClockSource(LL_RCC_LPUART1_CLKSOURCE_PCLK1);
    /* The standard HAL init enables TX on PC1. Configure SWAP before enabling the UART so
     * PC1, wired to the board's TX, is never driven. The I2C lease keeps PCLK1 at 64 MHz. */
    LL_LPUART_SetTXRXSwap(LPUART1, LL_LPUART_TXRX_SWAPPED);
    LL_LPUART_ConfigCharacter(
        LPUART1, LL_LPUART_DATAWIDTH_8B, LL_LPUART_PARITY_NONE, LL_LPUART_STOPBITS_1);
    LL_LPUART_SetTransferDirection(LPUART1, LL_LPUART_DIRECTION_TX_RX);
    b->uart_baud = BRIDGE_UART_BAUD_DEFAULT;
    LL_LPUART_SetBaudRate(LPUART1, 64000000UL, LL_LPUART_PRESCALER_DIV1, b->uart_baud);
    LL_LPUART_EnableFIFO(LPUART1);
    furi_hal_gpio_init_ex(
        BB_SDA, GpioModeAltFunctionPushPull, GpioPullUp, GpioSpeedLow, GpioAltFn8LPUART1);
    furi_hal_gpio_init_ex(
        BB_SCL, GpioModeAltFunctionPushPull, GpioPullUp, GpioSpeedLow, GpioAltFn8LPUART1);
    furi_stream_buffer_reset(b->uart_rx);
    furi_hal_serial_dma_rx_start(b->uart, uart_rx_callback, b, false);
    furi_hal_serial_resume(b->uart);
    uart_set_baud(b, uart_target_baud(b)); /* works only with the UART on */
    return true;
}

static void uart_stop(Bridge* b) {
    furi_hal_serial_dma_rx_stop(b->uart);
    furi_hal_serial_tx_wait_complete(b->uart);
    furi_hal_gpio_init(BB_SCL, GpioModeAnalog, GpioPullNo, GpioSpeedLow);
    furi_hal_gpio_init(BB_SDA, GpioModeAnalog, GpioPullNo, GpioSpeedLow);
    furi_hal_serial_suspend(b->uart);
    furi_hal_bus_disable(FuriHalBusLPUART1);
}

/** UART console -> I2C. USB stays connected. */
static void leave_console(Bridge* b) {
    uart_stop(b);
    engine_activate(b, b->st.engine);
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.console = false;
    furi_mutex_release(b->mutex);
    b->rx_len = 0;
}

static void set_console(Bridge* b, bool console) {
    if(b->st.console == console) return;

    bool busy = console && !uart_start(b);
    if(!console) {
        leave_console(b);
    } else {
        furi_mutex_acquire(b->mutex, FuriWaitForever);
        if(busy) b->st.uart_failures++;
        b->st.console = !busy;
        furi_mutex_release(b->mutex);
    }

    if(!busy) {
        /* Discard any queued host bytes before the endpoint starts speaking the other protocol. */
        b->rx_len = 0;
        b->usb_first = true;
        furi_hal_usb_reinit();
    }
}

/** Returns true if the host has greeted the app: the first packet after opening the port is HELLO.
 * It is not sent to the board, and no more of the board's data to the host. */
static bool uart_bridge(Bridge* b, bool read_usb) {
    /* At full speed as much comes in while one USB packet goes out, and more if other threads run
     * in between. The host gets up to four packets per pass, so that uart_rx does not overflow. */
    uint8_t data[4 * CDC_DATA_SZ];
    if(read_usb) {
        FURI_CRITICAL_ENTER();
        int32_t len = furi_hal_cdc_receive(I2CB_CDC_CH, data, CDC_DATA_SZ);
        /* 0: the packet has just come, its interrupt is still pending */
        uint32_t baud = b->usb_rx_baud ? b->usb_rx_baud : uart_target_baud(b);
        bool first = b->usb_rx_baud ? b->usb_rx_first : b->usb_first;
        if(len > 0 && !b->usb_rx_baud) b->usb_first = false;
        b->usb_rx_baud = 0;
        FURI_CRITICAL_EXIT();
        if(first && len == 2 && data[0] == CMD_HELLO && data[1] == 0) return true;
        if(len > 0) {
            /* The rate may have been changed after this packet was received. */
            uart_set_baud(b, baud);
            furi_hal_serial_tx(b->uart, data, len);
            furi_mutex_acquire(b->mutex, FuriWaitForever);
            b->st.uart_tx_bytes += len;
            furi_mutex_release(b->mutex);
            /* Process at most one USB packet before checking menu/stop events again. */
            furi_thread_flags_set(furi_thread_get_id(b->thread), EvtCdcRx);
        }
    }
    if(!b->usb_rx_baud) uart_set_baud(b, uart_target_baud(b));

    /* The host must get the data faster than it comes, also while the screen is being drawn. Not for
     * furi_hal_serial_tx() above: it waits in a loop and would stop the threads below. */
    FuriThreadPriority priority = furi_thread_get_current_priority();
    furi_thread_set_current_priority(FuriThreadPriorityHigh);
    size_t len = furi_stream_buffer_receive(b->uart_rx, data, sizeof(data), 0);
    size_t lost = len && b->usb_connected ? len - usb_send(b, data, len) : 0;
    if(lost) {
        FURI_CRITICAL_ENTER();
        if(b->usb_port_open) b->uart_lost_bytes += lost;
        FURI_CRITICAL_EXIT();
    }
    furi_thread_set_current_priority(priority);
    if(!furi_stream_buffer_is_empty(b->uart_rx)) {
        furi_thread_flags_set(furi_thread_get_id(b->thread), EvtUartRx);
    }
    return false;
}

/* ---------------------------------------------------------------- Protocol */

static void record_i2c_transfer(
    Bridge* b, BridgeI2cOperation operation, uint8_t address, uint8_t length, uint8_t status) {
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.i2c_last = (BridgeI2cTransfer){
        .operation = operation,
        .address = address,
        .status = status,
        .tick = furi_get_tick(),
    };
    if(status == BRIDGE_ST_OK) {
        if(operation == BridgeI2cWrite) b->st.i2c_write_bytes += length;
        if(operation == BridgeI2cRead) b->st.i2c_read_bytes += length;
    } else if(status == BRIDGE_ST_NACK) {
        b->st.nacks++;
    } else if(status == BRIDGE_ST_BUS_ERROR) {
        b->st.bus_errors++;
    }
    /* A refused WRITE is normal: microsnander sends MSTAR to a bridge that is on already. */
    if(address == SS_BRIDGE_ADDR && operation != BridgeI2cWrite && status != BRIDGE_ST_OK) {
        b->st.isp_ready = false;
    }
    furi_mutex_release(b->mutex);
}

static void set_speed(Bridge* b, uint8_t speed) {
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.speed = speed;
    furi_mutex_release(b->mutex);
    if(b->active == BridgeEngineHw) i2c_apply_speed(b, speed);
    FURI_LOG_I(TAG, "speed code %u", speed);
}

static void set_engine(Bridge* b, BridgeEngine engine) {
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.engine = engine;
    furi_mutex_release(b->mutex);
    /* while waiting for the SigmaStar power-on the pins stay on bit-bang */
    if(!b->st.console && b->st.ss_phase != SsPhaseWaiting) engine_activate(b, engine);
}

static void ss_handoff_to_usb(Bridge* b) {
    if(b->st.ss_phase == SsPhaseIdle || b->st.ss_phase == SsPhaseTakenOver) return;

    /* USB traffic takes over the bus from the temporary power-on engine. */
    engine_activate(b, b->st.engine);
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.ss_phase = b->st.ss_phase == SsPhaseWaiting ? SsPhaseTakenOver : SsPhaseIdle;
    furi_mutex_release(b->mutex);
}

static bool ss_isp_answers(Bridge* b);

/** Handles one complete request, returns true if the app should exit. */
static bool handle_request(Bridge* b, uint8_t cmd, const uint8_t* p, uint8_t len) {
    uint8_t* resp = b->tx;
    uint8_t status = BRIDGE_ST_BAD_REQUEST;
    uint8_t rlen = 0;
    bool exit = false;

    switch(cmd) {
    case CMD_HELLO:
        if(len == 0) {
            memcpy(resp + 3, "I2CB", 4);
            resp[7] = PROTO_VERSION;
            resp[8] = MAX_DATA;
            rlen = 6;
            status = BRIDGE_ST_OK;
        }
        break;
    case CMD_SPEED:
        if(len == 1) {
            if(p[0] < BRIDGE_SPEED_COUNT) {
                set_speed(b, p[0]);
                status = BRIDGE_ST_OK;
            } else if(p[0] == 3) {
                status = BRIDGE_ST_UNSUPPORTED; /* 750 kHz */
            }
        }
        break;
    case CMD_WRITE:
        if(len >= 2 && len <= 1 + MAX_DATA && p[0] < 0x80) {
            ss_handoff_to_usb(b);
            uint32_t t = DWT->CYCCNT;
            status = xfer(b, p[0], false, (uint8_t*)p + 1, len - 1, XFER_TIMEOUT_US);
            FURI_LOG_D(
                TAG, "W %02X n=%u st=%u %luus", p[0], len - 1, status,
                (DWT->CYCCNT - t) / furi_hal_cortex_instructions_per_microsecond());
            /* An ISP that is on already refuses its start: the host gets OK if it works. */
            if(status != BRIDGE_ST_OK && p[0] == SS_BRIDGE_ADDR && len == 6 &&
               memcmp(p + 1, "MSTAR", 5) == 0 && ss_isp_answers(b)) {
                status = BRIDGE_ST_OK;
            }
            record_i2c_transfer(b, BridgeI2cWrite, p[0], len - 1, status);
        }
        break;
    case CMD_READ:
        if(len == 2 && p[0] < 0x80 && p[1] <= MAX_DATA) {
            ss_handoff_to_usb(b);
            uint32_t t = DWT->CYCCNT;
            if(p[1] == 0) {
                status = probe(b, p[0], XFER_TIMEOUT_US);
            } else {
                status = xfer(b, p[0], true, resp + 3, p[1], XFER_TIMEOUT_US);
                if(status == BRIDGE_ST_OK) rlen = p[1];
            }
            FURI_LOG_D(
                TAG, "R %02X n=%u st=%u %luus", p[0], p[1], status,
                (DWT->CYCCNT - t) / furi_hal_cortex_instructions_per_microsecond());
            /* The debug port may be silent with the ISP on. microsnander probes it right after
             * 0x49 and would start the ISP again; a bus scan comes from 0x58 and gets the truth. */
            const BridgeI2cTransfer* last = &b->st.i2c_last;
            if(status != BRIDGE_ST_OK && p[0] == SS_DEBUG_ADDR && p[1] == 0 && b->st.isp_ready &&
               last->operation == BridgeI2cProbe && last->address == SS_BRIDGE_ADDR &&
               last->status == BRIDGE_ST_OK && ss_isp_answers(b)) {
                status = BRIDGE_ST_OK;
            }
            BridgeI2cOperation operation = p[1] == 0 ? BridgeI2cProbe : BridgeI2cRead;
            record_i2c_transfer(b, operation, p[0], p[1], status);
        }
        break;
    case CMD_STATE:
        if(len == 0) {
            furi_mutex_acquire(b->mutex, FuriWaitForever);
            resp[3] = b->st.isp_started ? 1 : 0;
            furi_mutex_release(b->mutex);
            rlen = 1;
            status = BRIDGE_ST_OK;
        }
        break;
    case CMD_EXIT:
        if(len == 0) {
            status = BRIDGE_ST_OK;
            exit = true;
        }
        break;
    default:
        break;
    }

    resp[0] = cmd | 0x80;
    resp[1] = status;
    resp[2] = rlen;
    usb_send(b, resp, 3 + rlen);
    return exit;
}

static void usb_receive(Bridge* b) {
    for(;;) {
        uint8_t pkt[CDC_DATA_SZ];
        int32_t got = furi_hal_cdc_receive(I2CB_CDC_CH, pkt, sizeof(pkt));
        if(got <= 0) break;
        size_t n = MIN((size_t)got, sizeof(b->rx) - b->rx_len);
        memcpy(b->rx + b->rx_len, pkt, n);
        b->rx_len += n;
        b->rx_tick = furi_get_tick();
    }

    while(b->rx_len >= 2 && b->rx_len >= 2u + b->rx[1]) {
        size_t frame = 2u + b->rx[1];
        if(handle_request(b, b->rx[0], b->rx + 2, b->rx[1])) {
            /* let the host get the response before USB is reconfigured */
            if(furi_semaphore_acquire(b->tx_sem, TX_TIMEOUT_MS) == FuriStatusOk) {
                furi_semaphore_release(b->tx_sem);
            }
            if(b->exit_cb) b->exit_cb(b->exit_ctx);
        }
        memmove(b->rx, b->rx + frame, b->rx_len - frame);
        b->rx_len -= frame;
    }
}

/* ---------------------------------------------------------------- SigmaStar start */

#define SS_W(a, ...)                                       \
    {.addr = (a),                                          \
     .read_len = 0,                                        \
     .len = sizeof((const uint8_t[]){__VA_ARGS__}),        \
     .data = (const uint8_t[]){__VA_ARGS__}}
#define SS_R(a, n) {.addr = (a), .read_len = (n), .len = 0, .data = NULL}

#define SS_STEP_REG 10 /* 0x59 READ 1 */
#define SS_STEP_ID_COMMAND 14
#define SS_STEP_ID_READ_MODE 15
#define SS_STEP_END 17

static const BridgeSsStep ss_steps[SS_STEP_COUNT] = {
    SS_W(SS_DEBUG_ADDR, 'S', 'E', 'R', 'D', 'B'),
    SS_W(SS_DEBUG_ADDR, 0x81),
    SS_W(SS_DEBUG_ADDR, 0x83),
    SS_W(SS_DEBUG_ADDR, 0x84),
    SS_W(SS_DEBUG_ADDR, 0x53),
    SS_W(SS_DEBUG_ADDR, 0x7F),
    SS_W(SS_DEBUG_ADDR, 0x35),
    SS_W(SS_DEBUG_ADDR, 0x71),
    SS_W(SS_DEBUG_ADDR, 0x10, 0x00, 0x00, 0x0E, 0x12, 0x00, 0x00),
    SS_W(SS_DEBUG_ADDR, 0x10, 0x00, 0x00, 0x0E, 0x12, 0x00),
    SS_R(SS_DEBUG_ADDR, 1),
    SS_W(SS_DEBUG_ADDR, 0x34),
    SS_W(SS_DEBUG_ADDR, 0x45),
    SS_W(SS_BRIDGE_ADDR, 'M', 'S', 'T', 'A', 'R'),
    [SS_STEP_ID_COMMAND] = SS_W(SS_BRIDGE_ADDR, 0x10, 0x9F, 0x00),
    [SS_STEP_ID_READ_MODE] = SS_W(SS_BRIDGE_ADDR, 0x11),
    [SS_STEP_ID] = SS_R(SS_BRIDGE_ADDR, 2),
    [SS_STEP_END] = SS_W(SS_BRIDGE_ADDR, 0x12),
};

const BridgeSsStep* bridge_ss_step(size_t index) {
    furi_check(index < SS_STEP_COUNT);
    return &ss_steps[index];
}

static uint8_t ss_step_xfer(Bridge* b, const BridgeSsStep* step, uint8_t* result) {
    if(step->read_len) {
        return xfer(b, step->addr, true, result, step->read_len, SS_XFER_TIMEOUT_US);
    }
    return xfer(b, step->addr, false, (uint8_t*)step->data, step->len, SS_XFER_TIMEOUT_US);
}

static bool ss_flash_id_valid(const uint8_t id[2]) {
    return !(id[0] == 0xFF && id[1] == 0xFF) && !(id[0] == 0x00 && id[1] == 0x00);
}

/** The read-ID part of the start sequence, with the end of the command. */
static bool ss_read_id(Bridge* b, uint8_t id[2]) {
    bool read_ok = ss_step_xfer(b, &ss_steps[SS_STEP_ID_COMMAND], NULL) == BRIDGE_ST_OK &&
                   ss_step_xfer(b, &ss_steps[SS_STEP_ID_READ_MODE], NULL) == BRIDGE_ST_OK &&
                   ss_step_xfer(b, &ss_steps[SS_STEP_ID], id) == BRIDGE_ST_OK;
    uint8_t end_status = ss_step_xfer(b, &ss_steps[SS_STEP_END], NULL);
    return read_ok && end_status == BRIDGE_ST_OK && ss_flash_id_valid(id);
}

/** Is the ISP on? For a host's request that failed: 0x49 has a command to end first, and a device
 * that refuses the end gets nothing more. Takes 0.1 s at most. */
static bool ss_isp_answers(Bridge* b) {
    uint8_t id[2] = {0};
    bool ready = ss_step_xfer(b, &ss_steps[SS_STEP_END], NULL) == BRIDGE_ST_OK && ss_read_id(b, id);
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.isp_ready = ready;
    furi_mutex_release(b->mutex);
    return ready;
}

static void ss_detect_isp(Bridge* b) {
    if(probe(b, SS_BRIDGE_ADDR, SS_XFER_TIMEOUT_US) != BRIDGE_ST_OK) return;

    /* An ACK alone also occurs before ISP starts. */
    uint8_t id[2] = {0};
    if(!ss_read_id(b, id)) return;

    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.isp_ready = true;
    furi_mutex_release(b->mutex);
    FURI_LOG_I(TAG, "SigmaStar ISP already active, flash ID %02X %02X", id[0], id[1]);
}

static void ss_run(Bridge* b) {
    b->ss_starting = true;
    uint8_t status[SS_STEP_COUNT];
    uint8_t reg = 0;
    uint8_t id[2] = {0, 0};
    uint32_t start = furi_get_tick();

    for(size_t i = 0; i < SS_STEP_COUNT; i++) {
        uint8_t buf[2] = {0, 0};
        status[i] = ss_step_xfer(b, &ss_steps[i], buf);
        if(i == SS_STEP_REG) reg = buf[0];
        if(i == SS_STEP_ID) memcpy(id, buf, 2);
    }
    uint32_t duration = furi_get_tick() - start;

    bool id_ok = status[SS_STEP_ID] == BRIDGE_ST_OK && ss_flash_id_valid(id);

    engine_activate(b, b->st.engine);
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    memcpy(b->st.ss_status, status, sizeof(status));
    b->st.ss_reg = reg;
    memcpy(b->st.ss_id, id, 2);
    b->st.ss_duration_ms = duration;
    b->st.ss_phase = id_ok ? SsPhaseReady : SsPhaseFailed;
    b->st.isp_ready = id_ok;
    if(id_ok) b->st.isp_started = true;
    furi_mutex_release(b->mutex);
    b->ss_starting = false;

    FURI_LOG_I(
        TAG,
        "SigmaStar start after %lu polls in %lu ms: ID %02X %02X, sequence %lu ms",
        b->ss_polls,
        start - b->ss_arm_tick,
        id[0],
        id[1],
        duration);
}

static void ss_arm(Bridge* b, uint32_t attempt) {
    engine_activate(b, BridgeEngineBitbang); /* the start only works bit-banged */
    b->ss_last_ack = furi_get_tick();
    b->ss_arm_tick = b->ss_last_ack;
    b->ss_polls = 0;
    b->ss_period = furi_hal_cortex_timer_get(0);
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.ss_attempt = attempt;
    b->st.ss_phase = SsPhaseWaiting;
    b->st.isp_ready = false;
    b->st.ss_answering = false;
    b->st.ss_silent_ms = 0;
    furi_mutex_release(b->mutex);
}

/** One poll of 0x49 while waiting. Runs the start sequence once 0x49 answers after silence. */
static void ss_poll(Bridge* b) {
    /* the period counts from the start of the previous poll, loop overhead included */
    furi_hal_cortex_timer_wait(b->ss_period);
    b->ss_period = furi_hal_cortex_timer_get(SS_POLL_PERIOD_US);
    uint32_t now = furi_get_tick();
    bool ack = probe(b, SS_BRIDGE_ADDR, SS_XFER_TIMEOUT_US) == BRIDGE_ST_OK;
    b->ss_polls++;

    if(ack) {
        if(now - b->ss_last_ack >= SS_SILENCE_MS) {
            ss_run(b);
            return;
        }
        b->ss_last_ack = now;
    }

    furi_mutex_acquire(b->mutex, FuriWaitForever);
    b->st.ss_answering = ack;
    b->st.ss_silent_ms = now - b->ss_last_ack;
    furi_mutex_release(b->mutex);
}

/* ---------------------------------------------------------------- Worker */

static int32_t bridge_worker(void* context) {
    Bridge* b = context;

    /* USB: take the CDC channel from the CLI (as the GPIO USB-UART bridge does) */
    CliVcp* cli_vcp = furi_record_open(RECORD_CLI_VCP);
    furi_hal_usb_unlock();
    if(I2CB_CDC_CH == 0) {
        cli_vcp_disable(cli_vcp);
        furi_check(furi_hal_usb_set_config(&usb_cdc_single, NULL) == true);
    } else {
        furi_check(furi_hal_usb_set_config(&usb_cdc_dual, NULL) == true);
        cli_vcp_enable(cli_vcp);
    }
    furi_hal_cdc_set_callbacks(I2CB_CDC_CH, (CdcCallbacks*)&cdc_callbacks, b);
    cdc_config(b, furi_hal_cdc_get_port_settings(I2CB_CDC_CH)); /* set before the app started */
    /* With the CLI already on usb_cdc_single the set_config above changes nothing, and a packet
     * the CLI left unread in the OUT endpoint would block the channel (no more rx events).
     * Reconnecting resets the endpoints; the host sees the port re-appear. */
    if(I2CB_CDC_CH == 0) furi_hal_usb_reinit();

    /* Keep the I2C lease across UART mode to reserve the shared pins and keep PCLK1 stable. */
    furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
    b->active = BridgeEngineCount;
    engine_activate(b, b->st.engine);
    ss_detect_isp(b);

    uint32_t last_yield = furi_get_tick();
    uint32_t last_rx_poll = last_yield;
    for(;;) {
        bool waiting = b->st.ss_phase == SsPhaseWaiting; /* only this thread changes the phase */
        uint32_t timeout = waiting ? 0 : RX_POLL_MS;
        uint32_t events = furi_thread_flags_wait(EVT_ALL, FuriFlagWaitAny, timeout);
        if(events & FuriFlagError) events = 0;

        if(events & EvtStop) break;
        if(events & EvtUsbState) {
            if(furi_semaphore_get_count(b->tx_sem) == 0) furi_semaphore_release(b->tx_sem);
            b->rx_len = 0;
        }
        if(events & EvtSpeed) set_speed(b, b->speed_req);
        if(events & EvtEngine) set_engine(b, b->engine_req);
        if(events & EvtSsArm) {
            uint32_t attempt = b->ss_attempt_req;
            set_console(b, false);
            ss_arm(b, attempt);
        }
        if(events & EvtSsCancel) {
            furi_mutex_acquire(b->mutex, FuriWaitForever);
            /* A cancel sent during the start sequence must not end the next attempt. */
            if(b->st.ss_phase == SsPhaseWaiting && b->st.ss_attempt == b->ss_cancel_req) {
                b->st.ss_phase = SsPhaseIdle;
                engine_activate(b, b->st.engine);
                FURI_LOG_I(
                    TAG,
                    "SigmaStar wait cancelled: %lu polls in %lu ms",
                    b->ss_polls,
                    furi_get_tick() - b->ss_arm_tick);
            }
            furi_mutex_release(b->mutex);
        }
        if((events & EvtMode) && b->st.ss_phase != SsPhaseWaiting) {
            set_console(b, b->console_req);
        }
        /* also read now and then without an rx event: a lost event must not wedge the channel */
        bool read_usb = (events & EvtCdcRx) || furi_get_tick() - last_rx_poll >= RX_POLL_MS;
        if(read_usb) last_rx_poll = furi_get_tick();
        if(b->st.console) {
            if(uart_bridge(b, read_usb)) {
                leave_console(b);
                handle_request(b, CMD_HELLO, NULL, 0);
            }
            continue;
        }
        if(read_usb) usb_receive(b);
        if(b->rx_len && furi_get_tick() - b->rx_tick >= REQ_TIMEOUT_MS) {
            FURI_LOG_W(TAG, "dropped %u bytes of a partial request", b->rx_len);
            b->rx_len = 0;
        }

        if(b->st.ss_phase == SsPhaseWaiting) {
            ss_poll(b);
            /* polling never blocks: let lower-priority threads run now and then */
            if(furi_get_tick() - last_yield >= 100) {
                furi_delay_tick(1);
                last_yield = furi_get_tick();
            }
        }
    }

    if(b->st.console) uart_stop(b);
    furi_hal_i2c_release(&furi_hal_i2c_handle_external);
    if(b->uart) furi_hal_serial_control_release(b->uart);

    /* USB: give the channel back to the CLI */
    furi_hal_cdc_set_callbacks(I2CB_CDC_CH, NULL, NULL);
    if(I2CB_CDC_CH != 0) cli_vcp_disable(cli_vcp);
    furi_hal_usb_unlock();
    furi_check(furi_hal_usb_set_config(&usb_cdc_single, NULL) == true);
    /* same as on start: do not hand the CLI an endpoint with our unread packet in it */
    if(I2CB_CDC_CH == 0) furi_hal_usb_reinit();
    cli_vcp_enable(cli_vcp);
    furi_record_close(RECORD_CLI_VCP);

    return 0;
}

Bridge* bridge_start(BridgeExitCallback exit_cb, void* context) {
    Bridge* b = malloc(sizeof(Bridge));
    memset(b, 0, sizeof(Bridge));
    b->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    b->tx_sem = furi_semaphore_alloc(1, 1);
    b->uart_rx = furi_stream_buffer_alloc(UART_RX_BUFFER_SIZE, 1);
    b->exit_cb = exit_cb;
    b->exit_ctx = context;
    b->i2c = furi_hal_i2c_handle_external.bus->i2c;
    b->st.speed = BRIDGE_SPEED_DEFAULT;
    b->st.engine = BRIDGE_ENGINE_DEFAULT;
    b->uart_baud_req = BRIDGE_UART_BAUD_AUTO;
    b->host_baud = BRIDGE_UART_BAUD_DEFAULT;
    b->thread = furi_thread_alloc_ex("I2cBridgeWorker", 2048, bridge_worker, b);
    furi_thread_start(b->thread);
    return b;
}

void bridge_stop(Bridge* b) {
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtStop);
    furi_thread_join(b->thread);
    furi_thread_free(b->thread);
    furi_stream_buffer_free(b->uart_rx);
    furi_semaphore_free(b->tx_sem);
    furi_mutex_free(b->mutex);
    free(b);
}

void bridge_get_state(Bridge* b, BridgeState* state) {
    furi_mutex_acquire(b->mutex, FuriWaitForever);
    *state = b->st;
    furi_mutex_release(b->mutex);
    FURI_CRITICAL_ENTER();
    state->uart_rx_bytes = b->uart_rx_bytes;
    state->uart_lost_bytes = b->uart_lost_bytes;
    FURI_CRITICAL_EXIT();
    state->uart_baud_setting = b->uart_baud_req;
    state->uart_baud = b->uart_baud;
    state->usb_connected = b->usb_connected;
    state->usb_port_open = b->usb_port_open;
    state->ss_starting = b->ss_starting;
}

void bridge_set_speed(Bridge* b, uint8_t speed) {
    furi_check(speed < BRIDGE_SPEED_COUNT);
    b->speed_req = speed;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtSpeed);
}

void bridge_set_engine(Bridge* b, BridgeEngine engine) {
    furi_check(engine < BridgeEngineCount);
    b->engine_req = engine;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtEngine);
}

void bridge_set_console(Bridge* b, bool console) {
    b->console_req = console;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtMode);
}

void bridge_set_uart_baud(Bridge* b, uint32_t baud) {
    furi_check(
        baud == BRIDGE_UART_BAUD_AUTO ||
        (baud >= BRIDGE_UART_BAUD_MIN && baud <= BRIDGE_UART_BAUD_MAX));
    b->uart_baud_req = baud;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtUartBaud);
}

uint32_t bridge_ss_arm(Bridge* b) {
    uint32_t attempt = ++b->ss_attempt_req;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtSsArm);
    return attempt;
}

void bridge_ss_cancel(Bridge* b) {
    b->ss_cancel_req = b->ss_attempt_req;
    furi_thread_flags_set(furi_thread_get_id(b->thread), EvtSsCancel);
}
