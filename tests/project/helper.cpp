#include "shared.h"

static int calls = 500; // logic.cpp has a variable with the same name. Each file must keep its own.

int helper_calls() { return ++calls; }

int helper_value()
{
    return 3 + header_value() - 1;
}
