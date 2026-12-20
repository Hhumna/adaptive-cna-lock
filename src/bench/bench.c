#include "lock.h"

#include <stdio.h>

/* Registry of all locks selectable by name. */
static const lock_ops_t *const ALL_LOCKS[] = {
    &pthread_lock_ops,
    &spin_tas_ops,
    &ticket_ops,
    &mcs_ops,
    &cna_ops,
    &adaptive_cna_ops,
};

int main(void) {
    size_t count = sizeof(ALL_LOCKS) / sizeof(ALL_LOCKS[0]);
    printf("adaptive-cna-lock benchmark placeholder\n");
    printf("Registered locks (%zu):", count);
    for (size_t i = 0; i < count; i++) {
        printf(" %s", ALL_LOCKS[i]->name);
    }
    printf("\n");
    /* TODO: Parse args, pin threads, run workload, emit CSV stats & histogram. */
    return 0;
}
