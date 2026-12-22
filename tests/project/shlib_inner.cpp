#include "shlib_private.h"

static int step = 10;
int shlib_inner_count;
extern const int shlib_table[3] = {10, 20, 30};

int shlib_inner()
{
    shlib_inner_count++;
    return step;
}

int same_name() { return 7; }
