#pragma once

#include <furi.h>

/* I2C engines: bit-banged GPIO (like Linux i2c-algo-bit) or the STM32 I2C3 */
typedef enum {
    BridgeEngineBitbang,
    BridgeEngineHw,
    BridgeEngineCount,
} BridgeEngine;

#define BRIDGE_ENGINE_DEFAULT BridgeEngineHw

/* Speed codes of the SPEED command: 0, 1, 2. Bit-bang: ~20, ~50, ~100 kHz; hardware: 20, 100,
 * 400 kHz (see bridge_speed_khz). */
#define BRIDGE_SPEED_COUNT   3
#define BRIDGE_SPEED_DEFAULT 2

/* UART console rate: set by the host (CDC line coding) or in the menu */
#define BRIDGE_UART_BAUD_AUTO    0 /* menu setting: the host's rate */
#define BRIDGE_UART_BAUD_DEFAULT 115200UL /* "Auto" until the host sets a rate */
#define BRIDGE_UART_BAUD_MIN     9600UL
#define BRIDGE_UART_BAUD_MAX     921600UL

/* Statuses of protocol responses and of single I2C transactions */
#define BRIDGE_ST_OK          0
#define BRIDGE_ST_NACK        1
#define BRIDGE_ST_BAD_REQUEST 2
#define BRIDGE_ST_BUS_ERROR   3
#define BRIDGE_ST_UNSUPPORTED 4

typedef enum {
    BridgeI2cNone,
    BridgeI2cWrite,
    BridgeI2cRead,
    BridgeI2cProbe,
} BridgeI2cOperation;

typedef struct {
    BridgeI2cOperation operation;
    uint8_t address;
    uint8_t status;
    uint32_t tick;
} BridgeI2cTransfer;

/* "SigmaStar: start at power-on" */
typedef enum {
    SsPhaseIdle,
    SsPhaseWaiting,
    SsPhaseTakenOver, /* a host I2C request ended the waiting */
    SsPhaseReady, /* this and SsPhaseFailed: until the host's next I2C request */
    SsPhaseFailed,
} SsPhase;

#define SS_STEP_COUNT 18
#define SS_STEP_45     12 /* 0x59 WRITE 45: NACKed on successful starts too */
#define SS_STEP_BRIDGE 13 /* first command to 0x49 */
#define SS_STEP_ID     16 /* read flash ID from 0x49 */
#define SS_SILENCE_MS  300

/* One transaction of the SigmaStar start sequence */
typedef struct {
    uint8_t addr;
    uint8_t read_len; /* 0: write */
    uint8_t len;
    const uint8_t* data;
} BridgeSsStep;

typedef struct {
    /* USB */
    bool usb_connected; /* configured by the host */
    bool usb_port_open; /* DTR set (display only, the protocol does not depend on it) */

    /* Bridge */
    bool console;
    uint32_t uart_failures; /* attempts to enter the console while LPUART was in use */
    uint32_t uart_baud_setting; /* selected in the menu, BRIDGE_UART_BAUD_AUTO or a rate */
    uint32_t uart_baud; /* in force */
    uint64_t uart_tx_bytes;
    uint64_t uart_rx_bytes;
    uint64_t uart_lost_bytes; /* received, but not given to the host while the USB port was open;
                                 counted anew each time the port opens */
    BridgeEngine engine; /* selected in the menu; the SigmaStar start always uses bit-bang */
    uint8_t speed;
    uint64_t i2c_write_bytes;
    uint64_t i2c_read_bytes;
    BridgeI2cTransfer i2c_last;
    uint32_t nacks;
    uint32_t bus_errors;
    bool isp_ready; /* flash ID confirmed at startup or after the latest power-on attempt; cleared
                       when the host fails to read or probe 0x49 */
    bool isp_started; /* an on-device power-on attempt succeeded (protocol STATE) */

    /* SigmaStar start */
    SsPhase ss_phase;
    uint32_t ss_attempt; /* arm request already processed by the worker */
    bool ss_starting; /* the power-on sequence is running */
    bool ss_answering; /* 0x49 answered the last probe */
    uint32_t ss_silent_ms; /* how long 0x49 has been silent */
    uint8_t ss_status[SS_STEP_COUNT];
    uint8_t ss_reg; /* byte read back from 0x59 */
    uint8_t ss_id[2]; /* SPI NAND ID read through 0x49 */
    uint32_t ss_duration_ms;
} BridgeState;

typedef struct Bridge Bridge;

typedef void (*BridgeExitCallback)(void* context);

/** Takes CDC channel 0 from the CLI, acquires the external I2C and starts serving requests. */
Bridge* bridge_start(BridgeExitCallback exit_cb, void* context);

/** Stops the worker, gives USB back to the CLI and releases I2C (pins go to analog). */
void bridge_stop(Bridge* bridge);

void bridge_get_state(Bridge* bridge, BridgeState* state);

void bridge_set_speed(Bridge* bridge, uint8_t speed);

void bridge_set_engine(Bridge* bridge, BridgeEngine engine);

/** Switches between USB-to-UART console and the I2C protocol. */
void bridge_set_console(Bridge* bridge, bool console);

/** Sets the UART console rate; BRIDGE_UART_BAUD_AUTO: the host sets it. */
void bridge_set_uart_baud(Bridge* bridge, uint32_t baud);

/** Starts waiting for the SigmaStar board's power-on and returns the request's attempt ID. */
uint32_t bridge_ss_arm(Bridge* bridge);

/** Stops waiting (results of a finished run are kept). */
void bridge_ss_cancel(Bridge* bridge);

/** Step of the start sequence, index < SS_STEP_COUNT. */
const BridgeSsStep* bridge_ss_step(size_t index);

uint32_t bridge_speed_khz(BridgeEngine engine, uint8_t speed);

const char* bridge_engine_name(BridgeEngine engine);
