/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_MACH_LANTIQ_MANGLE_PORT_H
#define __ASM_MACH_LANTIQ_MANGLE_PORT_H

#include <linux/swab.h>
#include <asm/addrspace.h>

#define __swizzle_addr_b(port)	(port)
#define __swizzle_addr_w(port)	(port)
#define __swizzle_addr_l(port)	(port)
#define __swizzle_addr_q(port)	(port)

/*
 * The parallel PCI host bridge on Danube, AR9 and VR9 byte-swaps all
 * PIO data crossing the FPI-to-PCI boundary; its only other mode is
 * word-invariant big-endian, never byte-invariant little-endian.
 * Device registers in the window therefore read byte-reversed.
 * pci-lantiq sets ltq_pci_swapped_window when it initialises the
 * bridge, and readw/readl and writew/writel then swap the data back
 * for addresses inside the window.  Byte accesses through the bridge
 * are address-preserved and need no swizzle.
 */
extern bool ltq_pci_swapped_window;

#define __ltq_pci_swapped(a) \
	(ltq_pci_swapped_window && \
	 (((unsigned long)(a) & ~0x01ffffffUL) == \
	  (unsigned long)CKSEG1ADDR(0x18000000)))

#define ioswabb(a, x)		(x)
#define __mem_ioswabb(a, x)	(x)
#define ioswabw(a, x)		(__ltq_pci_swapped(a) ? swab16(x) : (x))
#define __mem_ioswabw(a, x)	((__force u16)cpu_to_le16(x))
#define ioswabl(a, x)		(__ltq_pci_swapped(a) ? swab32(x) : (x))
#define __mem_ioswabl(a, x)	((__force u32)cpu_to_le32(x))
#define ioswabq(a, x)		(x)
#define __mem_ioswabq(a, x)	((__force u64)cpu_to_le64(x))

#endif /* __ASM_MACH_LANTIQ_MANGLE_PORT_H */
