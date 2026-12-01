#pragma once
#include <stdint.h>

/* Read a u32/u64 (cell-size agnostic) property of /chosen. Returns 0 if absent. */
int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
/* Pointer/length of a /chosen property (e.g. "bootargs"). Returns 0 if absent. */
int fdt_chosen_str(uintptr_t fdt, const char *prop, const char **s, uint32_t *len);
