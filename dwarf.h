#ifndef DWARF_H
#define DWARF_H

#include "utils.h"

struct cg;
struct obj;
struct diag;
struct global_info;
struct types;
struct dwarf;

struct dwarf *dwarf_new(struct diag *diag);
void dwarf_function(struct dwarf *d, const struct cg *g, u32 sym);
void dwarf_global(struct dwarf *d, const struct global_info *info, u32 sym);
bool dwarf_finish(struct dwarf *d, const struct types *types, struct obj *obj, u16 machine, u32 abs_reloc);
void dwarf_free(struct dwarf *d);

#endif
