#pragma once

#include <stddef.h>

void setup_mode_init();        // Call once in app_main before the loop
bool setup_mode_button_pressed(); // Returns true if button is held (debounced)
void enter_setup_mode();       // Blocks until portal confirmation or a new button press; reboots on exit
// Reads only the saved primary number. Removes common display formatting;
// returns false (and clears the output) if missing, malformed or too long.
bool setup_mode_get_phone_number(char *buffer, size_t capacity);
// Reads the saved name; false if missing, empty, or the buffer is too small.
bool setup_mode_get_name(char *buffer, size_t capacity);

// Normalized saved recipient: index 0 driver; indices 1..3 emergency contacts.
bool setup_mode_get_contact(unsigned index, char *buffer, size_t capacity);
// Normalized voice call destination. Clears the output if missing or invalid.
bool setup_mode_get_emergency_call_number(char *buffer, size_t capacity);
bool setup_mode_emergency_alerts_enabled();
