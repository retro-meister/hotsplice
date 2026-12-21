#include "shared.h"

int shared_total;

int other_value(void)
{
    return 5 + header_value() - header_value();
}
