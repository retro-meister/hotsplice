// The smallest program that reloads. Run it, change the number in message(), save, and watch the output change.
#include "hotsplice.h"

#include <stdio.h>

#ifdef _WIN32
#include <windows.h>
#define sleep_ms(ms) Sleep(ms)
#else
#include <unistd.h>
#define sleep_ms(ms) usleep((ms) * 1000)
#endif

static int frames; // Keeps counting across reloads.

static int message(void)
{
    return 1;
}

int main(void)
{
    hotsplice_init(NULL);
    for (;;)
    {
        hotsplice_poll();
        printf("frame %d: message() returns %d\n", frames++, message());
        fflush(stdout);
        sleep_ms(500);
    }
}
