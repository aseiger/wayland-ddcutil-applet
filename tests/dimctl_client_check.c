/*
 * dimctl_client_check.c - exercise src/dimctl_client.c against a real session.
 *
 * Build & run:
 *   gcc -O2 -Wall -o build/dimctl_check tests/dimctl_client_check.c src/dimctl_client.c
 *   ./build/dimctl_check 25        # must spawn the daemon if it is not up
 *   ./build/dimctl_check off
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/dimctl_client.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <percent|off|ping>\n", argv[0]);
        return 2;
    }

    if (!strcmp(argv[1], "off"))
        printf("off -> rc=%d\n", dimctl_off());
    else if (!strcmp(argv[1], "ping"))
        printf("ping -> %s\n", dimctl_ping() ? "alive" : "no daemon");
    else {
        double pct = atof(argv[1]);
        printf("set %.2f%% -> rc=%d, daemon now %s\n",
               pct, dimctl_set_percent(pct),
               dimctl_ping() ? "alive" : "MISSING");
    }
    return 0;
}
