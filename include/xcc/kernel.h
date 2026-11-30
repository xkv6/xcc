#ifndef _XCC_KERNEL_H
#define _XCC_KERNEL_H

/* The interrupt helpers operate on x86 RFLAGS or RISC-V supervisor SIE. */
#define xcc_cpu_relax() __builtin_xcc_cpu_relax()
#define xcc_io_fence() __builtin_xcc_io_fence()
#define xcc_irq_save() __builtin_xcc_irq_save()
#define xcc_irq_restore(flags) __builtin_xcc_irq_restore(flags)
#define xcc_irq_disable() __builtin_xcc_irq_disable()
#define xcc_irq_enable() __builtin_xcc_irq_enable()
#define xcc_wait_for_interrupt() __builtin_xcc_wait_for_interrupt()

#ifdef __x86_64__
#define XCC_INTERRUPT __attribute__((interrupt))
#define xcc_in8(port) __builtin_xcc_in8(port)
#define xcc_in16(port) __builtin_xcc_in16(port)
#define xcc_in32(port) __builtin_xcc_in32(port)
#define xcc_out8(port, value) __builtin_xcc_out8(port, value)
#define xcc_out16(port, value) __builtin_xcc_out16(port, value)
#define xcc_out32(port, value) __builtin_xcc_out32(port, value)
#define xcc_read_cr(reg) __builtin_xcc_read_cr(reg)
#define xcc_write_cr(reg, value) __builtin_xcc_write_cr(reg, value)
#define xcc_invlpg(addr) __builtin_xcc_invlpg((unsigned long)(addr))
#define xcc_read_msr(reg) __builtin_xcc_read_msr(reg)
#define xcc_write_msr(reg, value) __builtin_xcc_write_msr(reg, value)
#endif

#ifdef __riscv
#define XCC_MACHINE_INTERRUPT __attribute__((interrupt("machine")))
#define XCC_SUPERVISOR_INTERRUPT __attribute__((interrupt("supervisor")))
#define xcc_read_csr(reg) __builtin_xcc_read_csr(reg)
#define xcc_write_csr(reg, value) __builtin_xcc_write_csr(reg, value)
#define xcc_set_csr(reg, bits) __builtin_xcc_set_csr(reg, bits)
#define xcc_clear_csr(reg, bits) __builtin_xcc_clear_csr(reg, bits)
#define xcc_sfence_vma(addr, asid) __builtin_xcc_sfence_vma((unsigned long)(addr), asid)
#define xcc_fence_i() __builtin_xcc_fence_i()
#endif

#endif
