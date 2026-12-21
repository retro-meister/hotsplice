#include "shared.h"

int shared_total;

// Never edited by the tests.
int other_seed(void *anything)
{
    (void)anything;
    return 5;
}

int other_value(void)
{
    return 5 + header_value() - header_value();
}
