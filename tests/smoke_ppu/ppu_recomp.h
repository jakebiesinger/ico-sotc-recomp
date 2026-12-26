/* Synthetic minimal ppu_recomp.h matching ps3recomp tools/ppu_lifter.py ABI.
 * Used exclusively to compile- and link-test the ico and sotc port harnesses
 * without requiring copyrighted PS3 game binaries. */
#pragma once
#include <stdint.h>
#include <string.h>

#include "ppu_context.h"

#ifdef __cplusplus
extern "C" {
#endif

uint8_t  vm_read8 (uint64_t addr);
uint16_t vm_read16(uint64_t addr);
uint32_t vm_read32(uint64_t addr);
uint64_t vm_read64(uint64_t addr);
void     vm_write8 (uint64_t addr, uint8_t  val);
void     vm_write16(uint64_t addr, uint16_t val);
void     vm_write32(uint64_t addr, uint32_t val);
void     vm_write64(uint64_t addr, uint64_t val);
int      ppu_stwcx32(uint64_t addr, uint32_t expected, uint32_t val);
int      ppu_stdcx64(uint64_t addr, uint64_t expected, uint64_t val);

extern uint8_t* vm_base;
extern int      vm_inline_ok;
extern int      vm_inline_st_ok;
extern uint32_t ppu_vm_size;
extern uint32_t ppu_hle_inject_base;

typedef struct {
    uint32_t addr;
    void (*func)(ppu_context*);
} ppu_func_entry;

extern const ppu_func_entry function_table[];
extern const uint64_t       function_table_count;

void ppu_recomp_register(void);
void ps3_indirect_call(ppu_context* ctx);
void ps3_syscall(ppu_context* ctx);
void ps3_hle_call(uint32_t nid, ppu_context* ctx);

#ifdef __cplusplus
}
#endif
