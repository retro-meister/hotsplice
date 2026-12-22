#include "shlib.h"

int same_name(); // In helper.cpp. The shared library has its own function with this name.

// Code in the program that calls into the shared library and reads its variable.
int uses_shlib()
{
    return 100 * same_name() + shlib_value() + (shlib_state > 40 ? 0 : 5000);
}
