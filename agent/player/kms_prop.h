/* KMS object properties. */
#ifndef PLAYER_KMS_PROP_H
#define PLAYER_KMS_PROP_H

#include "common.h"

uint32_t prop_id(uint32_t obj, uint32_t type, const char *name);
uint64_t prop_enum(uint32_t obj, uint32_t type, const char *name, const char *val_name);
uint64_t prop_value(uint32_t obj, uint32_t type, const char *name);

#endif
