#define DMOD_ENABLE_REGISTRATION    ON
#include "dmuart_port.h"
#include "dmod.h"
#include "dm_sw_ring.h"
#include "esp32p4_uart.h"
#include "dmdma_lease.h"
#include <errno.h>
#include <string.h>

/*
 * The UART port of the ESP32-P4, revision 3.x (UART0 .. UART4: instance 0 .. 4).
 *
 * - The clock of the baud rate is the XTAL (40 MHz): it does not move when dmclk changes the CPU / bus frequency. The clock, its
 *   source and divider and the resets of the UARTs are in HP_SYS_CLKRST on this chip, not in the UART.
 * - The pads are those the IO_MUX gives the UART (UART0: GPIO37 TX, GPIO38 RX - the console of the ROM and of the boards). Other pads
 *   (through the GPIO matrix: dmuart_port_set_pins()) are not supported yet: -ENOTSUP.
 * - The receiver of an instance with a ring is served by the DMA, as on the STM32F7: the UHCI0 takes the bytes of the UART and gives
 *   them to the AHB-GDMA (dmdma, a stream leased with dmdma_lease_*), which writes them into a buffer of the heap "dma" (the uncached
 *   internal RAM: what the GDMA writes the CPU reads). The UHCI ends a block when the line has been quiet for the time of ten bits (its
 *   EOF ends the transfer: the flow controller of the peripheral of dmdma) or when the buffer is full; the block is moved into the ring
 *   and the next one is started at once (meanwhile the bytes wait in the FIFO of the UART, 128 of them). There is one UHCI: the first
 *   instance that gets a ring has it. dmuart_port_set_rx_dma(false) keeps an instance off it.
 * - Without the DMA (no UHCI, no free stream, no heap "dma", forbidden) the receiver is served by the interrupt of the UART: the FIFO
 *   (128 bytes) is moved into the ring of the driver when it holds 32 bytes or when the line has been quiet for the time of ten bits.
 * - The interrupts go through the interrupt matrix to fixed lines of the CLIC (esp32p4_uart.h), which dmod-boot dispatches to
 *   DMOD_IRQ_HANDLER(line); the GDMA's are dmdma's.
 * - 9-bit words, MSB-first order and the DMA are not in the chip's UART (-ENOTSUP / nothing to do).
 */

#define RX_FULL_THRESHOLD       32U     /* bytes in the FIFO that call the interrupt */
#define RX_TIMEOUT_BITS         10U     /* quiet line (in bit times) that calls it for fewer bytes */
#define TX_SPIN_BAUD_MIN        460800U /* below it a wait for the FIFO sleeps, above it spins (the FIFO is quickly empty) */
#define WAIT_LOOPS_MAX          4000000U
#define WAIT_SLEEPS_MAX         2000U
#define RX_DRAIN_MAX            UART_FIFO_SIZE
#define RX_DMA_BUFFER_SIZE      1024U   /* the block of the DMA: what arrives before the line is idle (more is the next block) */
#define RX_DMA_HEAP_NAME        "dma"   /* dmod-boot's heap of the uncached internal RAM */

typedef struct
{
    bool                            initialized;
    dmuart_baudrate_t               baudrate;
    dmuart_port_interrupt_handler_t handler;
    void                           *user_ptr;
    dm_sw_ring_t                    ring;
    dmuart_int_trigger_t            trigger;
} uart_state_t;

static uart_state_t s_uart[ESP32P4_UART_COUNT];

/* The RX by DMA of an instance */
typedef struct
{
    dmdma_lease_t   lease;              /* the stream of the GDMA, NULL: none */
    volatile bool   active;             /* the DMA receives (else the interrupt of the UART) */
    uint8_t        *buffer;             /* RX_DMA_BUFFER_SIZE bytes of the heap "dma" */
    bool            forbidden;          /* dmuart_port_set_rx_dma(false) */
} rx_dma_t;

static rx_dma_t s_rx_dma[ESP32P4_UART_COUNT];
static int s_uhci_owner = -1;           /* the instance the UHCI0 serves, -1: none */

static void rx_dma_stop(dmuart_instance_t instance);
static bool rx_dma_start(dmuart_instance_t instance);

/* ---- DMOD lifecycle ---- */

int dmod_init(const Dmod_Config_t *Config)
{
    DMOD_LOG_INFO("DMUART port module initialized (ESP32-P4)\n");
    return 0;
}

int dmod_deinit(void)
{
    for (dmuart_instance_t i = 0; i < ESP32P4_UART_COUNT; i++)
    {
        if (s_uart[i].initialized)
            dmuart_port_deinit(i);
    }
    DMOD_LOG_INFO("DMUART port module deinitialized (ESP32-P4)\n");
    return 0;
}

/* ---- helpers ---- */

static inline volatile uint32_t *reg(uint32_t address)
{
    return (volatile uint32_t *)address;
}

static inline volatile uint32_t *ureg(dmuart_instance_t instance, uint32_t offset)
{
    return reg(esp32p4_uart_base(instance) + offset);
}

static int validate_instance(dmuart_instance_t instance)
{
    return instance < ESP32P4_UART_COUNT ? 0 : -1;
}

/** The configuration written to the registers is copied to the clock domain of the core. */
static void update_registers(dmuart_instance_t instance)
{
    *ureg(instance, UART_REG_UPDATE) |= UART_REG_UPDATE_BIT;
    uint32_t guard = WAIT_LOOPS_MAX;
    while ((*ureg(instance, UART_REG_UPDATE) & UART_REG_UPDATE_BIT) && --guard != 0U) { }
}

/** The clocks of the instance: of its registers (APB), the system one and the source of the baud rate (the XTAL, not divided) */
static void periph_clock(dmuart_instance_t instance, bool enable)
{
    Dmod_EnterCritical();
    if (enable)
    {
        *reg(HP_SYS_CLKRST_SOC_CLK_CTRL2) |= BIT(7U + instance);
        *reg(HP_SYS_CLKRST_SOC_CLK_CTRL1) |= BIT(18U + instance);
        *reg(HP_SYS_CLKRST_UART_CLK_CTRL(instance)) = (*reg(HP_SYS_CLKRST_UART_CLK_CTRL(instance)) & ~UART_SCLK_SRC_M)
                                                    | (UART_SCLK_SRC_XTAL << UART_SCLK_SRC_S) | UART_SCLK_EN;
        *reg(HP_SYS_CLKRST_UART_DIV_CTRL(instance)) &= ~(UART_SCLK_DIV_NUM_M | UART_SCLK_DIV_FRAC_M);
    }
    else
    {
        *reg(HP_SYS_CLKRST_UART_CLK_CTRL(instance)) &= ~UART_SCLK_EN;
    }
    Dmod_ExitCritical();
}

/** Resets the UART: the cores of the transmitter and the receiver are held in reset over the reset of the module, as ESP-IDF does
 *  (else the line can output garbage). */
static void periph_reset(dmuart_instance_t instance)
{
    const uint32_t bits = BIT(8U + instance) | BIT(13U + instance);
    Dmod_EnterCritical();
    *ureg(instance, UART_CLK_CONF) |= UART_CLK_CONF_TX_RST_CORE | UART_CLK_CONF_RX_RST_CORE;
    *reg(HP_SYS_CLKRST_HP_RST_EN1) |= bits;
    *reg(HP_SYS_CLKRST_HP_RST_EN1) &= ~bits;
    *ureg(instance, UART_CLK_CONF) &= ~(UART_CLK_CONF_TX_RST_CORE | UART_CLK_CONF_RX_RST_CORE);
    Dmod_ExitCritical();
}

static void fifo_reset(dmuart_instance_t instance)
{
    *ureg(instance, UART_CONF0) |= UART_CONF0_RXFIFO_RST | UART_CONF0_TXFIFO_RST;
    *ureg(instance, UART_CONF0) &= ~(UART_CONF0_RXFIFO_RST | UART_CONF0_TXFIFO_RST);
}

static inline uint32_t rx_count(dmuart_instance_t instance)
{
    return *ureg(instance, UART_STATUS) & UART_STATUS_RXFIFO_CNT_M;
}

static inline uint32_t tx_count(dmuart_instance_t instance)
{
    return (*ureg(instance, UART_STATUS) & UART_STATUS_TXFIFO_CNT_M) >> UART_STATUS_TXFIFO_CNT_S;
}

static inline bool tx_idle(dmuart_instance_t instance)
{
    return tx_count(instance) == 0U && (*ureg(instance, UART_FSM_STATUS) & UART_FSM_ST_UTX_OUT_M) == 0U;
}

/** Routes the source of the UART to its line of the CLIC (the map register takes the id of the CLIC) and enables or disables the line */
static void cpu_line(dmuart_instance_t instance, bool enable)
{
    const uint32_t id = CLIC_EXT_INTR_OFFSET + esp32p4_uart_line(instance);
    Dmod_EnterCritical();
    if (enable)
    {
        *reg(INTMTX_UART_MAP_REG(instance)) = id;
        *reg(CLIC_INT_CTRL_REG(id)) |= CLIC_INT_IE;
    }
    else
    {
        *reg(CLIC_INT_CTRL_REG(id)) &= ~CLIC_INT_IE;
    }
    Dmod_ExitCritical();
}

/* ---- lifecycle ---- */

dmod_dmuart_port_api_declaration(1.0, int, _init, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return -1;
    uart_state_t *u = &s_uart[instance];

    periph_reset(instance);
    periph_clock(instance, true);

    /* the clocks of the transmitter and the receiver (the source, the XTAL, is chosen in HP_SYS_CLKRST: periph_clock()) */
    *ureg(instance, UART_CLK_CONF) |= UART_CLK_CONF_TX_SCLK_EN | UART_CLK_CONF_RX_SCLK_EN;

    /* 8N1, the registers clocked, FIFOs empty */
    *ureg(instance, UART_CONF0) = (3UL << UART_CONF0_BIT_NUM_S) | (1UL << UART_CONF0_STOP_S);
    *ureg(instance, UART_CONF1) = UART_CONF1_CLK_EN | RX_FULL_THRESHOLD;
    fifo_reset(instance);

    *ureg(instance, UART_TOUT_CONF) = UART_TOUT_CONF_RX_TOUT_EN | (RX_TIMEOUT_BITS << UART_TOUT_CONF_THRHD_S);
    update_registers(instance);

    *ureg(instance, UART_INT_ENA) = 0U;
    *ureg(instance, UART_INT_CLR) = UART_INT_ALL;

    u->baudrate = 0U;
    u->trigger = dmuart_int_trigger_off;
    u->initialized = true;
    if (u->ring != NULL && !s_rx_dma[instance].forbidden)
        (void)rx_dma_start(instance);               /* (the ring was given before: no DMA, by interrupt) */
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _deinit, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return -1;
    uart_state_t *u = &s_uart[instance];

    u->initialized = false;
    rx_dma_stop(instance);
    cpu_line(instance, false);
    *ureg(instance, UART_INT_ENA) = 0U;
    *ureg(instance, UART_INT_CLR) = UART_INT_ALL;
    u->trigger = dmuart_int_trigger_off;
    return 0;
}

/** Pads of the signals: the ones of the IO_MUX only for now (UART0: GPIO37 / GPIO38), the GPIO matrix is not served yet */
dmod_dmuart_port_api_declaration(1.0, int, _set_pins, ( dmuart_instance_t instance, int tx_pin, int rx_pin, int rts_pin, int cts_pin ))
{
    if (validate_instance(instance) != 0) return -1;
    if (tx_pin < 0 && rx_pin < 0 && rts_pin < 0 && cts_pin < 0) return 0;
    return -ENOTSUP;
}

/* ---- data transfer ---- */

/** Waits for a place in the TX FIFO. Sleeps when the baud rate is low (the FIFO takes long to empty), else spins. */
static int wait_tx_room(dmuart_instance_t instance)
{
    const uart_state_t *u = &s_uart[instance];
    uint32_t loops = WAIT_LOOPS_MAX;
    uint32_t sleeps = WAIT_SLEEPS_MAX;
    while (tx_count(instance) >= UART_FIFO_SIZE)
    {
        if (u->baudrate != 0U && u->baudrate < TX_SPIN_BAUD_MIN)
        {
            if (--sleeps == 0U) return -ETIMEDOUT;
            Dmod_ThreadSleep(1);
        }
        else if (--loops == 0U)
        {
            return -ETIMEDOUT;
        }
    }
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _transmit, ( dmuart_instance_t instance, const uint8_t* data, size_t size ))
{
    if (validate_instance(instance) != 0 || (data == NULL && size != 0U)) return -1;

    for (size_t i = 0; i < size; i++)
    {
        if (wait_tx_room(instance) != 0) return -1;
        *ureg(instance, UART_FIFO) = data[i];
    }

    /* wait for the last bit to leave */
    const uart_state_t *u = &s_uart[instance];
    uint32_t loops = WAIT_LOOPS_MAX;
    uint32_t sleeps = WAIT_SLEEPS_MAX;
    while (!tx_idle(instance))
    {
        if (u->baudrate != 0U && u->baudrate < TX_SPIN_BAUD_MIN)
        {
            if (--sleeps == 0U) return -1;
            Dmod_ThreadSleep(1);
        }
        else if (--loops == 0U)
        {
            return -1;
        }
    }
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _receive, ( dmuart_instance_t instance, uint8_t* data, size_t size, size_t* received ))
{
    if (validate_instance(instance) != 0 || data == NULL || received == NULL) return -1;
    uart_state_t *u = &s_uart[instance];

    if (u->ring != NULL)
    {
        *received = (size_t)dm_sw_ring_read(u->ring, data, (dm_sw_ring_capacity_t)size);
        return 0;
    }

    /* no ring: the bytes that are in the FIFO (and those that come in the next few milliseconds) */
    *received = 0;
    uint32_t sleeps = 20U;
    while (*received < size)
    {
        uint32_t n = rx_count(instance);
        if (n == 0U)
        {
            if (*received != 0U || --sleeps == 0U) break;
            Dmod_ThreadSleep(1);
            continue;
        }
        while (n-- != 0U && *received < size)
            data[(*received)++] = (uint8_t)(*ureg(instance, UART_FIFO) & 0xFFU);
    }

    uint32_t status = *ureg(instance, UART_INT_RAW);
    if (status & (UART_INT_PARITY_ERR | UART_INT_FRM_ERR | UART_INT_RXFIFO_OVF))
    {
        *ureg(instance, UART_INT_CLR) = UART_INT_PARITY_ERR | UART_INT_FRM_ERR | UART_INT_RXFIFO_OVF;
        return -1;
    }
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _flush, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return -1;
    const uart_state_t *u = &s_uart[instance];

    uint32_t loops = WAIT_LOOPS_MAX;
    uint32_t sleeps = WAIT_SLEEPS_MAX;
    while (!tx_idle(instance))
    {
        if (u->baudrate != 0U && u->baudrate < TX_SPIN_BAUD_MIN)
        {
            if (--sleeps == 0U) return -1;
            Dmod_ThreadSleep(1);
        }
        else if (--loops == 0U)
        {
            return -1;
        }
    }

    /* discard what has been received, and the error flags */
    *ureg(instance, UART_CONF0) |= UART_CONF0_RXFIFO_RST;
    *ureg(instance, UART_CONF0) &= ~UART_CONF0_RXFIFO_RST;
    *ureg(instance, UART_INT_CLR) = UART_INT_PARITY_ERR | UART_INT_FRM_ERR | UART_INT_RXFIFO_OVF;
    return 0;
}

/* ---- line parameters ---- */

dmod_dmuart_port_api_declaration(1.0, int, _set_baudrate, ( dmuart_instance_t instance, dmuart_baudrate_t baudrate ))
{
    if (validate_instance(instance) != 0 || baudrate == 0U) return -1;

    /* 12 bits of the integer part and 4 of the fraction; below ~9.8 kbaud the source clock is divided as well */
    uint32_t max_div = UART_CLKDIV_INT_M;
    uint32_t sclk_div = (UART_SCLK_HZ + (uint64_t)max_div * baudrate - 1U) / ((uint64_t)max_div * baudrate);
    if (sclk_div == 0U || sclk_div > 256U) return -ERANGE;
    uint32_t clk_div = (uint32_t)(((uint64_t)UART_SCLK_HZ << 4) / ((uint64_t)baudrate * sclk_div));
    if ((clk_div >> 4) == 0U) return -ERANGE;                   /* faster than the source clock allows */

    *ureg(instance, UART_CLKDIV) = (clk_div >> 4) | ((clk_div & 0xFU) << UART_CLKDIV_FRAG_S);
    Dmod_EnterCritical();
    *reg(HP_SYS_CLKRST_UART_DIV_CTRL(instance)) = (*reg(HP_SYS_CLKRST_UART_DIV_CTRL(instance)) & ~(UART_SCLK_DIV_NUM_M | UART_SCLK_DIV_FRAC_M))
                                                | (sclk_div - 1U);
    Dmod_ExitCritical();
    update_registers(instance);
    s_uart[instance].baudrate = baudrate;
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_baudrate_t, _get_baudrate, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return 0;
    uint32_t div = *ureg(instance, UART_CLKDIV);
    uint32_t clk_div = ((div & UART_CLKDIV_INT_M) << 4) | ((div >> UART_CLKDIV_FRAG_S) & 0xFU);
    uint32_t sclk_div = (*reg(HP_SYS_CLKRST_UART_DIV_CTRL(instance)) & UART_SCLK_DIV_NUM_M) + 1U;
    if (clk_div == 0U) return 0;
    return (dmuart_baudrate_t)(((uint64_t)UART_SCLK_HZ << 4) / ((uint64_t)clk_div * sclk_div));
}

dmod_dmuart_port_api_declaration(1.0, int, _set_word_length, ( dmuart_instance_t instance, dmuart_word_length_t word_length ))
{
    if (validate_instance(instance) != 0) return -1;
    uint32_t bits;
    switch (word_length)
    {
        case dmuart_word_length_7: bits = 2UL; break;
        case dmuart_word_length_8: bits = 3UL; break;
        default:                   return -ENOTSUP;     /* the chip has 5 to 8 bits */
    }
    *ureg(instance, UART_CONF0) = (*ureg(instance, UART_CONF0) & ~UART_CONF0_BIT_NUM_M) | (bits << UART_CONF0_BIT_NUM_S);
    update_registers(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_word_length_t, _get_word_length, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return dmuart_word_length_8;
    return ((*ureg(instance, UART_CONF0) & UART_CONF0_BIT_NUM_M) >> UART_CONF0_BIT_NUM_S) == 2UL ? dmuart_word_length_7 : dmuart_word_length_8;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_parity, ( dmuart_instance_t instance, dmuart_parity_t parity ))
{
    if (validate_instance(instance) != 0) return -1;
    uint32_t conf0 = *ureg(instance, UART_CONF0) & ~(UART_CONF0_PARITY_EN | UART_CONF0_PARITY_ODD);
    if (parity == dmuart_parity_even)     conf0 |= UART_CONF0_PARITY_EN;
    else if (parity == dmuart_parity_odd) conf0 |= UART_CONF0_PARITY_EN | UART_CONF0_PARITY_ODD;
    *ureg(instance, UART_CONF0) = conf0;
    update_registers(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_parity_t, _get_parity, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return dmuart_parity_none;
    uint32_t conf0 = *ureg(instance, UART_CONF0);
    if (!(conf0 & UART_CONF0_PARITY_EN)) return dmuart_parity_none;
    return (conf0 & UART_CONF0_PARITY_ODD) ? dmuart_parity_odd : dmuart_parity_even;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_stop_bit, ( dmuart_instance_t instance, dmuart_stop_bit_t stop_bit ))
{
    if (validate_instance(instance) != 0) return -1;
    uint32_t value = stop_bit == dmuart_stop_bit_2 ? 3UL : 1UL;     /* 1: one stop bit, 2: one and a half, 3: two */
    *ureg(instance, UART_CONF0) = (*ureg(instance, UART_CONF0) & ~UART_CONF0_STOP_M) | (value << UART_CONF0_STOP_S);
    update_registers(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_stop_bit_t, _get_stop_bit, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return dmuart_stop_bit_1;
    return ((*ureg(instance, UART_CONF0) & UART_CONF0_STOP_M) >> UART_CONF0_STOP_S) == 3UL ? dmuart_stop_bit_2 : dmuart_stop_bit_1;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_bit_order, ( dmuart_instance_t instance, dmuart_bit_order_t bit_order ))
{
    if (validate_instance(instance) != 0) return -1;
    return bit_order == dmuart_bit_order_lsb_first ? 0 : -ENOTSUP;      /* the chip sends the LSB first only */
}

dmod_dmuart_port_api_declaration(1.0, dmuart_bit_order_t, _get_bit_order, ( dmuart_instance_t instance ))
{
    (void)instance;
    return dmuart_bit_order_lsb_first;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_invert, ( dmuart_instance_t instance, dmuart_invert_t invert ))
{
    if (validate_instance(instance) != 0) return -1;
    uint32_t conf0 = *ureg(instance, UART_CONF0) & ~(UART_CONF0_TXD_INV | UART_CONF0_RXD_INV);
    if (invert & dmuart_invert_tx) conf0 |= UART_CONF0_TXD_INV;
    if (invert & dmuart_invert_rx) conf0 |= UART_CONF0_RXD_INV;
    *ureg(instance, UART_CONF0) = conf0;
    update_registers(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_invert_t, _get_invert, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return dmuart_invert_none;
    uint32_t conf0 = *ureg(instance, UART_CONF0);
    int result = dmuart_invert_none;
    if (conf0 & UART_CONF0_TXD_INV) result |= dmuart_invert_tx;
    if (conf0 & UART_CONF0_RXD_INV) result |= dmuart_invert_rx;
    return (dmuart_invert_t)result;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_loopback, ( dmuart_instance_t instance, dmuart_loopback_t loopback ))
{
    if (validate_instance(instance) != 0) return -1;
    if (loopback == dmuart_loopback_on) *ureg(instance, UART_CONF0) |= UART_CONF0_LOOPBACK;
    else                                *ureg(instance, UART_CONF0) &= ~UART_CONF0_LOOPBACK;
    update_registers(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, dmuart_loopback_t, _get_loopback, ( dmuart_instance_t instance ))
{
    if (validate_instance(instance) != 0) return dmuart_loopback_off;
    return (*ureg(instance, UART_CONF0) & UART_CONF0_LOOPBACK) ? dmuart_loopback_on : dmuart_loopback_off;
}

/* ---- interrupts ---- */

/** The interrupts of the UART for a trigger; the received bytes are the DMA's when it serves the instance (the UHCI empties the FIFO) */
static uint32_t trigger_to_mask(dmuart_instance_t instance, dmuart_int_trigger_t trigger)
{
    const bool dma = s_rx_dma[instance].active;
    uint32_t mask = 0U;
    if ((trigger & dmuart_int_trigger_rx_not_empty) && !dma) mask |= UART_INT_RXFIFO_FULL | UART_INT_RXFIFO_TOUT;
    if (trigger & dmuart_int_trigger_tx_empty)     mask |= UART_INT_TXFIFO_EMPTY;
    if (trigger & dmuart_int_trigger_tx_complete)  mask |= UART_INT_TX_DONE;
    if ((trigger & dmuart_int_trigger_idle) && !dma) mask |= UART_INT_RXFIFO_TOUT;
    if (trigger & dmuart_int_trigger_error)        mask |= UART_INT_PARITY_ERR | UART_INT_FRM_ERR | UART_INT_RXFIFO_OVF;
    return mask;
}

static void apply_interrupt_trigger(dmuart_instance_t instance)
{
    uint32_t mask = trigger_to_mask(instance, s_uart[instance].trigger);
    *ureg(instance, UART_INT_CLR) = UART_INT_ALL;
    *ureg(instance, UART_INT_ENA) = mask;
    cpu_line(instance, mask != 0U);
}

dmod_dmuart_port_api_declaration(1.0, int, _set_interrupt_trigger, ( dmuart_instance_t instance, dmuart_int_trigger_t trigger ))
{
    if (validate_instance(instance) != 0) return -1;
    s_uart[instance].trigger = trigger;
    apply_interrupt_trigger(instance);
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _read_interrupt_trigger, ( dmuart_instance_t instance, dmuart_int_trigger_t *out_trigger ))
{
    if (validate_instance(instance) != 0 || out_trigger == NULL) return -1;
    *out_trigger = s_uart[instance].trigger;
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _add_interrupt_handler,
    ( dmuart_instance_t instance, dmuart_port_interrupt_handler_t handler, void *user_ptr ))
{
    if (validate_instance(instance) != 0 || handler == NULL) return -1;
    s_uart[instance].user_ptr = user_ptr;
    s_uart[instance].handler = handler;
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _remove_interrupt_handler, ( dmuart_instance_t instance, void *user_ptr ))
{
    if (validate_instance(instance) != 0) return -1;
    if (s_uart[instance].user_ptr == user_ptr)
    {
        s_uart[instance].handler = NULL;
        s_uart[instance].user_ptr = NULL;
    }
    return 0;
}

/* ---- RX by DMA (the UHCI0 and a stream of the AHB-GDMA) ---- */

/** The UHCI0 serves the instance: the bytes of its receiver go to the GDMA, an idle line is an EOF */
static void uhci_attach(dmuart_instance_t instance)
{
    Dmod_EnterCritical();
    *reg(HP_SYS_CLKRST_SOC_CLK_CTRL2) |= HP_SYS_CLKRST_UHCI_APB_CLK_EN;
    *reg(HP_SYS_CLKRST_SOC_CLK_CTRL1) |= HP_SYS_CLKRST_UHCI_SYS_CLK_EN;
    *reg(HP_SYS_CLKRST_HP_RST_EN1) |= HP_SYS_CLKRST_RST_EN_UHCI;
    *reg(HP_SYS_CLKRST_HP_RST_EN1) &= ~HP_SYS_CLKRST_RST_EN_UHCI;
    Dmod_ExitCritical();

    *reg(UHCI_CONF0) = UHCI_CONF0_CLK_EN;
    *reg(UHCI_CONF1) = 0U;
    *reg(UHCI_ESCAPE_CONF) = 0U;                    /* no separator, no escapes: the bytes as they are (ESP-IDF: else it loses data) */
    *reg(UHCI_CONF0) = UHCI_CONF0_CLK_EN | ((uint32_t)instance << UHCI_CONF0_UART_SEL_S) | UHCI_CONF0_UART_IDLE_EOF_EN
                     | UHCI_CONF0_TX_RST | UHCI_CONF0_RX_RST;
    *reg(UHCI_CONF0) &= ~(UHCI_CONF0_TX_RST | UHCI_CONF0_RX_RST);

    /* the idle line that ends a block: the same time as the RX timeout of the interrupt path */
    *ureg(instance, UART_IDLE_CONF) = (*ureg(instance, UART_IDLE_CONF) & ~UART_IDLE_CONF_RX_THRHD_M) | RX_TIMEOUT_BITS;
    update_registers(instance);
}

static void uhci_detach(void)
{
    *reg(UHCI_CONF0) = 0U;
    Dmod_EnterCritical();
    *reg(HP_SYS_CLKRST_SOC_CLK_CTRL1) &= ~HP_SYS_CLKRST_UHCI_SYS_CLK_EN;
    *reg(HP_SYS_CLKRST_SOC_CLK_CTRL2) &= ~HP_SYS_CLKRST_UHCI_APB_CLK_EN;
    Dmod_ExitCritical();
}

/** Starts the transfer of the next block (no allocation: an interrupt does it) */
static int rx_dma_arm(dmuart_instance_t instance)
{
    rx_dma_t *d = &s_rx_dma[instance];
    const dmdma_transfer_config_t cfg = {
        .direction             = dmdma_direction_peripheral_to_memory,
        .request               = UHCI_GDMA_PERI_SEL,
        .source_address        = (const void *)(uintptr_t)(esp32p4_uart_base(instance) + UART_FIFO),   /* (where the bytes come from) */
        .destination_address   = d->buffer,
        .source_width          = dmdma_data_width_byte,
        .destination_width     = dmdma_data_width_byte,
        .source_increment      = false,
        .destination_increment = true,
        .circular              = false,
        .priority              = dmdma_priority_high,
        .element_count         = RX_DMA_BUFFER_SIZE,
        .timeout_ms            = 0U,
    };
    const dmdma_stream_options_t options = {
        .flow_controller   = dmdma_flow_controller_peripheral,     /* the EOF of the UHCI (an idle line) ends the block */
        .fifo_threshold    = dmdma_fifo_direct,
        .source_burst      = dmdma_burst_single,
        .destination_burst = dmdma_burst_single,
    };
    return dmdma_lease_start_ex(d->lease, &cfg, &options);
}

/** A block has ended (an idle line, a full buffer) or failed: into the ring, the next one started, the driver told */
static void rx_dma_callback(dmdma_lease_t lease, dmdma_event_t event, void *user_ptr)
{
    const dmuart_instance_t instance = (dmuart_instance_t)(uintptr_t)user_ptr;
    uart_state_t *u = &s_uart[instance];
    rx_dma_t *d = &s_rx_dma[instance];

    if ((event & dmdma_event_aborted) != 0)
        return;                                     /* (rx_dma_stop()) */

    size_t remaining = dmdma_lease_get_remaining(lease);
    uint32_t n = remaining < RX_DMA_BUFFER_SIZE ? (uint32_t)(RX_DMA_BUFFER_SIZE - remaining) : 0U;
    uint8_t last = n != 0U ? d->buffer[n - 1U] : 0U;
    if (n != 0U && u->ring != NULL)
        dm_sw_ring_write(u->ring, d->buffer, (dm_sw_ring_capacity_t)n);

    dmuart_int_trigger_t trigger = dmuart_int_trigger_off;
    if (rx_dma_arm(instance) != 0)
    {
        /* the stream cannot go on: the interrupt of the UART takes the bytes from now on; the lease and the UHCI are given back by
           rx_dma_stop() (the thread of the driver: the ring removed, the instance closed) */
        d->active = false;
        *reg(UHCI_CONF0) &= ~UHCI_CONF0_UART_IDLE_EOF_EN;
        *reg(UHCI_CONF0) |= (7UL << UHCI_CONF0_UART_SEL_S);         /* 7, the value after the reset: no UART (the FIFO stays the UART's) */
        apply_interrupt_trigger(instance);
    }
    if (n != 0U && (u->trigger & dmuart_int_trigger_rx_not_empty))
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_rx_not_empty);
    if (n != 0U && (u->trigger & dmuart_int_trigger_idle) && (event & dmdma_event_complete) && remaining != 0U)
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_idle);
    if ((event & dmdma_event_error) != 0 && (u->trigger & dmuart_int_trigger_error))
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_error);

    dmuart_port_interrupt_handler_t handler = u->handler;
    if (handler != NULL && trigger != dmuart_int_trigger_off)
        handler(u->user_ptr, instance, trigger, last);
}

static void rx_dma_stop(dmuart_instance_t instance)
{
    rx_dma_t *d = &s_rx_dma[instance];
    d->active = false;
    if (d->lease != NULL)
    {
        dmdma_lease_t lease = d->lease;
        d->lease = NULL;
        dmdma_lease_set_callback(lease, NULL, NULL);
        dmdma_lease_abort(lease);
        dmdma_lease_release(lease);
    }
    if (s_uhci_owner == (int)instance)
    {
        uhci_detach();
        s_uhci_owner = -1;
    }
    if (d->buffer != NULL)
    {
        Dmod_Free(d->buffer);
        d->buffer = NULL;
    }
    if (s_uart[instance].initialized)
        apply_interrupt_trigger(instance);
}

/** Received by DMA from now on: false - the instance receives by the interrupt (the reason is logged) */
static bool rx_dma_start(dmuart_instance_t instance)
{
    rx_dma_t *d = &s_rx_dma[instance];
    if (d->active)
        return true;
    if (d->lease != NULL)
        rx_dma_stop(instance);                      /* (what a failed block left: given back, started again) */
    if (s_uhci_owner >= 0)
    {
        DMOD_LOG_INFO("dmuart_port: UART%u - the UHCI serves UART%d: receiving by interrupt\n", (unsigned)instance, s_uhci_owner);
        return false;
    }
    for (dmdma_stream_t stream = 0; d->lease == NULL && stream < 3U; stream++)
        d->lease = dmdma_lease_acquire(0, stream);
    if (d->lease == NULL)
    {
        DMOD_LOG_WARN("dmuart_port: UART%u - no free stream of the GDMA: receiving by interrupt\n", (unsigned)instance);
        return false;
    }
    d->buffer = Dmod_MallocTagged(RX_DMA_HEAP_NAME, RX_DMA_BUFFER_SIZE);
    if (d->buffer == NULL)
    {
        dmdma_lease_release(d->lease);
        d->lease = NULL;
        DMOD_LOG_WARN("dmuart_port: UART%u - no memory of the heap \"dma\" for the DMA buffer: receiving by interrupt\n", (unsigned)instance);
        return false;
    }

    s_uhci_owner = (int)instance;
    uhci_attach(instance);
    dmdma_lease_set_callback(d->lease, rx_dma_callback, (void *)(uintptr_t)instance);
    if (rx_dma_arm(instance) != 0)
    {
        DMOD_LOG_WARN("dmuart_port: UART%u - the DMA transfer did not start: receiving by interrupt\n", (unsigned)instance);
        rx_dma_stop(instance);
        return false;
    }
    d->active = true;
    apply_interrupt_trigger(instance);              /* the FIFO is the UHCI's now */
    return true;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_rx_ring, ( dmuart_instance_t instance, dm_sw_ring_t ring ))
{
    if (validate_instance(instance) != 0) return -1;
    if (ring == NULL)
        rx_dma_stop(instance);
    s_uart[instance].ring = ring;
    if (ring != NULL && s_uart[instance].initialized && !s_rx_dma[instance].forbidden)
        (void)rx_dma_start(instance);               /* (no DMA: by interrupt) */
    return 0;
}

dmod_dmuart_port_api_declaration(1.0, int, _set_rx_dma, ( dmuart_instance_t instance, bool enabled ))
{
    if (validate_instance(instance) != 0) return -1;
    s_rx_dma[instance].forbidden = !enabled;
    if (!enabled)
        rx_dma_stop(instance);
    return 0;
}

/* ---- the interrupt handlers (one line of the CLIC per UART, see esp32p4_uart.h) ---- */

static void uart_irq_handler(dmuart_instance_t instance)
{
    uart_state_t *u = &s_uart[instance];
    uint32_t st = *ureg(instance, UART_INT_ST);
    if (st == 0U) return;

    dmuart_int_trigger_t trigger = dmuart_int_trigger_off;
    uint8_t data = 0;

    /* Clear the flags BEFORE the FIFO is read: a byte that arrives while the FIFO is drained raises the flag again, and
       clearing afterwards would erase that request and leave the byte in the FIFO until the next one comes. */
    *ureg(instance, UART_INT_CLR) = st;

    if (st & (UART_INT_RXFIFO_FULL | UART_INT_RXFIFO_TOUT))
    {
        /* the FIFO into the ring, whatever it holds */
        uint8_t buf[RX_DRAIN_MAX];
        uint32_t n = rx_count(instance);
        if (n > RX_DRAIN_MAX) n = RX_DRAIN_MAX;
        for (uint32_t i = 0; i < n; i++)
            buf[i] = (uint8_t)(*ureg(instance, UART_FIFO) & 0xFFU);
        if (n != 0U)
        {
            data = buf[n - 1U];
            if (u->ring != NULL)
                dm_sw_ring_write(u->ring, buf, (dm_sw_ring_capacity_t)n);
            if (u->trigger & dmuart_int_trigger_rx_not_empty)
                trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_rx_not_empty);
        }
        if ((st & UART_INT_RXFIFO_TOUT) && (u->trigger & dmuart_int_trigger_idle))
            trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_idle);
    }
    if (st & UART_INT_TXFIFO_EMPTY)
    {
        /* the condition lasts while the FIFO is below the threshold: report it once, the trigger is armed again by
           dmuart_port_set_interrupt_trigger() */
        *ureg(instance, UART_INT_ENA) &= ~UART_INT_TXFIFO_EMPTY;
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_tx_empty);
    }
    if (st & UART_INT_TX_DONE)
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_tx_complete);
    if (st & (UART_INT_PARITY_ERR | UART_INT_FRM_ERR | UART_INT_RXFIFO_OVF))
        trigger = (dmuart_int_trigger_t)(trigger | dmuart_int_trigger_error);

    dmuart_port_interrupt_handler_t handler = u->handler;
    if (handler != NULL && trigger != dmuart_int_trigger_off)
        handler(u->user_ptr, instance, trigger, data);
}

DMOD_IRQ_HANDLER(3)  { uart_irq_handler(0); }   /* UART0: ESP32P4_UART0_LINE */
DMOD_IRQ_HANDLER(4)  { uart_irq_handler(1); }   /* UART1 */
DMOD_IRQ_HANDLER(5)  { uart_irq_handler(2); }   /* UART2 */
DMOD_IRQ_HANDLER(6)  { uart_irq_handler(3); }   /* UART3 */
DMOD_IRQ_HANDLER(7)  { uart_irq_handler(4); }   /* UART4 */
_Static_assert(ESP32P4_UART0_LINE == 3U && ESP32P4_UART4_LINE == 7U, "the handlers above are the lines of esp32p4_uart.h");
