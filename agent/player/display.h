/* Opening the display device and discovering its outputs and planes. */
#ifndef PLAYER_DISPLAY_H
#define PLAYER_DISPLAY_H

#include "common.h"

bool display_open(bool any_driver);
void discover_outputs(void);

#endif
