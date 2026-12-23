//
// A driver for qemu's "tulip" DEC 21143 NIC.
//
// see: Digital Semiconductor 21143 PCI/CardBus 10/100-Mb/s Ethernet
//      LAN Controller Hardware Reference Manual
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

// CSR register offsets from CSR0
#define CSR1 2   // Transmit Poll Demand
#define CSR3 6   // Receive List Base Address
#define CSR4 8   // Transmit List Base Address
#define CSR6 12  // Operation Mode
#define CSR7 14  // Interrupt Enable

// CSR6 (Operation Mode) bits
#define CSR6_SR  (1 << 1)   // Start Receive
#define CSR6_PR  (1 << 6)   // Promiscuous Mode
#define CSR6_ST  (1 << 13)  // Start Transmit
#define CSR6_B25 (1 << 25)  // Required bit 25

// CSR7 (Interrupt Enable) bits
#define CSR7_TI  (1 << 0)   // Transmit Interrupt
#define CSR7_RI  (1 << 6)   // Receive Interrupt
#define CSR7_NIS (1 << 16)  // Normal Interrupt Summary

// Descriptor flags
#define DES0_OWN (1 << 31)  // 1 = owned by NIC, 0 = owned by driver
#define DES1_ER  (1 << 25)  // End of Ring
#define TDES1_FS (1 << 29)  // First Segment
#define TDES1_LS (1 << 30)  // Last Segment

#define RING_SIZE  4
#define RX_BUF_LEN 1020

// Transmit descriptor (TDES0-TDES3)
struct tx_desc {
  uint32 des0;
  uint32 des1;
  uint32 des2;
  uint32 des3;
};

// Receive descriptor (RDES0-RDES3)
struct rx_desc {
  uint32 des0;
  uint32 des1;
  uint32 des2;
  uint32 des3;
};

static volatile uint32 *regs;
static struct tx_desc tx_ring[RING_SIZE];
static struct rx_desc rx_ring[RING_SIZE];
static struct spinlock tx_lock;
static int tx_idx = 0;

//
// called by pci_init().
// csrs is the memory address at which the
// tulip's 16 command and status registers (CSRs) are mapped.
//
void
tulip_init(volatile uint64 *xregs)
{
  regs = (volatile uint32 *)xregs;
  initlock(&tx_lock, "tulip_tx");

  // Initialize RX and TX rings (4 entries each)
  for (int i = 0; i < RING_SIZE; i++) {
    // RX descriptor setup
    void *buf = kalloc();
    if (buf == 0)
      panic("tulip_init: kalloc");

    rx_ring[i].des2 = (uint32)(uint64)buf;
    rx_ring[i].des1 = RX_BUF_LEN;
    if (i == RING_SIZE - 1)
      rx_ring[i].des1 |= DES1_ER;
    rx_ring[i].des3 = 0;
    rx_ring[i].des0 = DES0_OWN;

    // TX descriptor setup
    tx_ring[i].des0 = 0;
    tx_ring[i].des1 = (i == RING_SIZE - 1) ? DES1_ER : 0;
    tx_ring[i].des2 = 0;
    tx_ring[i].des3 = 0;
  }

  // Write ring base addresses to CSR3 (RX) and CSR4 (TX)
  regs[CSR3] = (uint32)(uint64)rx_ring;
  regs[CSR4] = (uint32)(uint64)tx_ring;

  // Enable interrupts (Normal, Receive, Transmit) in CSR7
  regs[CSR7] = CSR7_NIS | CSR7_RI | CSR7_TI;

  // Start device in CSR6 (bit 25, ST, SR, PR)
  regs[CSR6] = CSR6_B25 | CSR6_ST | CSR6_SR | CSR6_PR;
}

//
// buf contains an ethernet frame.
// tulip_xmit() should ask the tulip NIC to transmit the packet.
// the tulip driver should kfree(buf) when it's done.
//
int
tulip_xmit(char *buf, int len)
{
  acquire(&tx_lock);

  struct tx_desc *d = &tx_ring[tx_idx];

  // If the NIC still owns this descriptor, drop the packet
  if (d->des0 & DES0_OWN) {
    release(&tx_lock);
    kfree(buf);
    return -1;
  }

  // Free the buffer from the previous completed transmission
  if (d->des2 != 0) {
    kfree((void *)(uint64)d->des2);
  }

  // Preserve End-of-Ring flag on the last descriptor
  uint32 er = (tx_idx == RING_SIZE - 1) ? DES1_ER : 0;

  // Populate descriptor (buffer address, length, first and last segment)
  d->des2 = (uint32)(uint64)buf;
  d->des1 = er | TDES1_FS | TDES1_LS | (len & 0x7ff);

  // Hand descriptor over to the NIC last
  d->des0 = DES0_OWN;

  tx_idx = (tx_idx + 1) % RING_SIZE;

  // Trigger the NIC to poll the transmit ring
  regs[CSR1] = 1;

  release(&tx_lock);
  return 0;
}

// Additional CSR offsets for receive handling
#define CSR2 4   // Receive Poll Demand
#define CSR5 10  // Status Register

static int rx_idx = 0;

// Handle Tulip NIC interrupts
void
tulip_intr(void)
{
  // Acknowledge interrupts by writing back the set status bits in CSR5
  uint32 status = regs[CSR5];
  regs[CSR5] = status;

  // Process all receive descriptors returned by the NIC (OWN == 0)
  while ((rx_ring[rx_idx].des0 & DES0_OWN) == 0) {
    struct rx_desc *d = &rx_ring[rx_idx];

    // Extract frame length from RDES0 (bits 29:16)
    int len = (d->des0 >> 16) & 0x3fff;
    char *buf = (char *)(uint64)d->des2;

    // Pass received packet up to the network stack
    net_rx(buf, len);

    // Allocate a fresh buffer for the descriptor
    char *new_buf = kalloc();
    if (new_buf == 0)
      panic("tulip_intr: kalloc failed");

    // Preserve End-of-Ring flag on the last descriptor
    uint32 er = (rx_idx == RING_SIZE - 1) ? DES1_ER : 0;

    d->des2 = (uint32)(uint64)new_buf;
    d->des1 = RX_BUF_LEN | er;

    // Hand descriptor back to the NIC last
    d->des0 = DES0_OWN;

    rx_idx = (rx_idx + 1) % RING_SIZE;
  }

  // Wake up the NIC receive engine if it ran out of descriptors
  regs[CSR2] = 1;
}