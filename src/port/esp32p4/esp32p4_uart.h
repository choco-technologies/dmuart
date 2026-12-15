#ifndef ESP32P4_UART_H
#define ESP32P4_UART_H

/*
 * The registers of the UARTs of the ESP32-P4 (revision 3.x) that the port uses. The values are those of ESP-IDF 6.1
 * (components/soc/esp32p4/register/hw_ver3/soc: uart_reg.h, hp_sys_clkrst_reg.h, interrupt_core0_reg.h, reg_base.h;
 * components/soc/esp32p4/include/soc/clic_reg.h).
 */

#include <stdint.h>

#ifndef BIT
#define BIT(n) (1UL << (n))
#endif

#define ESP32P4_UART_COUNT          5U              /* the HP UARTs UART0..UART4 (the LP UART is not served) */
#define UART_FIFO_SIZE              128U

static inline uint32_t esp32p4_uart_base(uint32_t instance)
{
    return 0x500CA000UL + instance * 0x1000UL;      /* DR_REG_UART0_BASE .. DR_REG_UART4_BASE */
}

/* ---- the registers of a UART (offsets) ---- */
#define UART_FIFO                   0x00U
#define UART_INT_RAW                0x04U
#define UART_INT_ST                 0x08U
#define UART_INT_ENA                0x0CU
#define UART_INT_CLR                0x10U
#define UART_CLKDIV                 0x14U           /* UART_CLKDIV_SYNC_REG */
#define UART_STATUS                 0x1CU
#define UART_CONF0                  0x20U           /* UART_CONF0_SYNC_REG */
#define UART_CONF1                  0x24U
#define UART_TOUT_CONF              0x64U           /* UART_TOUT_CONF_SYNC_REG */
#define UART_FSM_STATUS             0x70U
#define UART_CLK_CONF               0x88U
#define UART_REG_UPDATE             0x98U

#define UART_INT_RXFIFO_FULL        BIT(0)
#define UART_INT_TXFIFO_EMPTY       BIT(1)
#define UART_INT_PARITY_ERR         BIT(2)
#define UART_INT_FRM_ERR            BIT(3)
#define UART_INT_RXFIFO_OVF         BIT(4)
#define UART_INT_RXFIFO_TOUT        BIT(8)
#define UART_INT_TX_DONE            BIT(14)
#define UART_INT_ALL                0x000FFFFFUL

#define UART_CLKDIV_INT_M           0x00000FFFUL
#define UART_CLKDIV_FRAG_S          20U

#define UART_STATUS_RXFIFO_CNT_M    0x000000FFUL
#define UART_STATUS_TXFIFO_CNT_S    16U
#define UART_STATUS_TXFIFO_CNT_M    (0xFFUL << UART_STATUS_TXFIFO_CNT_S)

#define UART_CONF0_PARITY_ODD       BIT(0)
#define UART_CONF0_PARITY_EN        BIT(1)
#define UART_CONF0_BIT_NUM_S        2U
#define UART_CONF0_BIT_NUM_M        (3UL << UART_CONF0_BIT_NUM_S)
#define UART_CONF0_STOP_S           4U
#define UART_CONF0_STOP_M           (3UL << UART_CONF0_STOP_S)
#define UART_CONF0_LOOPBACK         BIT(12)
#define UART_CONF0_RXD_INV          BIT(15)
#define UART_CONF0_TXD_INV          BIT(16)
#define UART_CONF0_RXFIFO_RST       BIT(22)
#define UART_CONF0_TXFIFO_RST       BIT(23)

#define UART_CONF1_RXFIFO_FULL_THRHD_M  0xFFUL
#define UART_CONF1_CLK_EN           BIT(21)         /* the clock of the registers */

#define UART_TOUT_CONF_RX_TOUT_EN   BIT(0)
#define UART_TOUT_CONF_THRHD_S      2U
#define UART_TOUT_CONF_THRHD_M      (0x3FFUL << UART_TOUT_CONF_THRHD_S)

#define UART_FSM_ST_UTX_OUT_M       (0xFUL << 4)

#define UART_CLK_CONF_TX_SCLK_EN    BIT(24)
#define UART_CLK_CONF_RX_SCLK_EN    BIT(25)
#define UART_CLK_CONF_TX_RST_CORE   BIT(26)
#define UART_CLK_CONF_RX_RST_CORE   BIT(27)

#define UART_REG_UPDATE_BIT         BIT(0)

/* ---- the clocks and the resets of the UARTs (HP_SYS_CLKRST, 0x500E6000) ---- */
#define HP_SYS_CLKRST_BASE          0x500E6000UL
#define HP_SYS_CLKRST_SOC_CLK_CTRL1 (HP_SYS_CLKRST_BASE + 0x18U)    /* the system clock of UARTn: bit 18 + n */
#define HP_SYS_CLKRST_SOC_CLK_CTRL2 (HP_SYS_CLKRST_BASE + 0x1CU)    /* the APB clock of UARTn: bit 7 + n */
#define HP_SYS_CLKRST_HP_RST_EN1    (HP_SYS_CLKRST_BASE + 0xC4U)    /* the reset of the core of UARTn: bit 8 + n, of its APB: bit 13 + n */
/* The source of the clock of UARTn: bits 24..25 (0: the XTAL) and its enable bit 26 of PERI_CLK_CTRL110 + 4n; the divider of it: bits
   0..7 (the integer part - 1) of the next register */
#define HP_SYS_CLKRST_UART_CLK_CTRL(n)  (HP_SYS_CLKRST_BASE + 0x68U + 4U * (n))
#define HP_SYS_CLKRST_UART_DIV_CTRL(n)  (HP_SYS_CLKRST_BASE + 0x6CU + 4U * (n))
#define UART_SCLK_SRC_S             24U
#define UART_SCLK_SRC_M             (3UL << UART_SCLK_SRC_S)
#define UART_SCLK_SRC_XTAL          0UL
#define UART_SCLK_EN                BIT(26)
#define UART_SCLK_DIV_NUM_M         0xFFUL
#define UART_SCLK_DIV_FRAC_M        0x00FFFF00UL    /* the numerator and the denominator of the fraction (kept 0) */

#define UART_SCLK_HZ                40000000UL      /* the XTAL: it does not move when the CPU / bus clocks change */

/* ---- the interrupts: the interrupt matrix of the core 0 (0x500D6000) and the CLIC (0x20800000) ---- */
#define INTMTX_CORE0_BASE           0x500D6000UL
#define INTMTX_UART_MAP_REG(n)      (INTMTX_CORE0_BASE + 0x7CU + 4U * (n))      /* the sources UART0..UART4: 31..35 */
#define CLIC_EXT_INTR_OFFSET        16U                                         /* the external line n is the id 16 + n */
#define CLIC_INT_CTRL_REG(id)       (0x20801000UL + 4U * (id))
#define CLIC_INT_IE                 BIT(8)

/*
 * The lines of the CLIC that the UARTs take (fixed, as on the ESP32-S3; dmod-boot keeps the line 1 for the tick of the RTOS:
 * src/mcu/esp32p4/dmboot_esp32p4_irq.h). dmod-boot has set every line up (the machine mode, level triggered, one level for all).
 */
#define ESP32P4_UART0_LINE          3U
#define ESP32P4_UART1_LINE          4U
#define ESP32P4_UART2_LINE          5U
#define ESP32P4_UART3_LINE          6U
#define ESP32P4_UART4_LINE          7U

static inline uint32_t esp32p4_uart_line(uint32_t instance)
{
    return ESP32P4_UART0_LINE + instance;
}

/* ---- the RX by DMA: the UHCI0 (one: one UART at a time) between the UART and the AHB-GDMA (dmdma, its PERI_SEL 2) ---- */
#define UART_IDLE_CONF              0x48U           /* UART_IDLE_CONF_SYNC_REG */
#define UART_IDLE_CONF_RX_THRHD_M   0x3FFUL         /* the idle line (bit times) that is the end of what was received */

#define UHCI0_BASE                  0x500DF000UL    /* DR_REG_UHCI_BASE */
#define UHCI_CONF0                  (UHCI0_BASE + 0x00U)
#define UHCI_CONF1                  (UHCI0_BASE + 0x14U)
#define UHCI_ESCAPE_CONF            (UHCI0_BASE + 0x20U)
#define UHCI_CONF0_TX_RST           BIT(0)
#define UHCI_CONF0_RX_RST           BIT(1)
#define UHCI_CONF0_UART_SEL_S       2U              /* 3 bits: the UART the UHCI serves */
#define UHCI_CONF0_UART_IDLE_EOF_EN BIT(8)          /* an idle line of the UART ends the received data (an EOF to the GDMA) */
#define UHCI_CONF0_CLK_EN           BIT(11)
#define UHCI_GDMA_PERI_SEL          2U              /* SOC_GDMA_TRIG_PERIPH_UHCI0 of the AHB-GDMA */

/* the clocks and the reset of the UHCI (HP_SYS_CLKRST) */
#define HP_SYS_CLKRST_UHCI_SYS_CLK_EN   BIT(17)     /* in SOC_CLK_CTRL1 */
#define HP_SYS_CLKRST_UHCI_APB_CLK_EN   BIT(6)      /* in SOC_CLK_CTRL2 */
#define HP_SYS_CLKRST_RST_EN_UHCI       BIT(18)     /* in HP_RST_EN1 */

#endif /* ESP32P4_UART_H */
