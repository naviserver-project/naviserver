/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "nsthread.h"

#ifdef HAVE_PTHREAD
#define READERS 4
#define ITERATIONS 20000u

static Ns_RWLock lock;

static void
Reader(void *UNUSED(arg))
{
    unsigned int i;

    for (i = 0u; i < ITERATIONS; ++i) {
        Ns_RWLockRdLock(&lock);
        Ns_RWLockUnlock(&lock);
    }
}

/* Check the public ten-field format, including the derived total. */
static bool
CheckStats(bool final)
{
    Tcl_DString  ds;
    TCL_SIZE_T   count, i;
    const char **rows;
    bool         ok = NS_FALSE;

    Tcl_DStringInit(&ds);
    Ns_RWLockList(&ds);
    if (Tcl_SplitList(NULL, ds.string, &count, &rows) == TCL_OK) {
        for (i = 0; i < count; ++i) {
            TCL_SIZE_T   n;
            const char **fields;

            if (Tcl_SplitList(NULL, rows[i], &n, &fields) != TCL_OK) {
                break;
            }
            if (n == 10 && strcmp(fields[0], "rwlock-stats-test") == 0) {
                unsigned long total = strtoul(fields[3], NULL, 10);
                unsigned long busy = strtoul(fields[4], NULL, 10);
                unsigned long reads = strtoul(fields[8], NULL, 10);
                unsigned long writes = strtoul(fields[9], NULL, 10);

                ok = total == reads + writes && writes == 1u
                    && (!final || (reads == READERS * ITERATIONS && busy <= total));
                Tcl_Free((char *)fields);
                break;
            }
            Tcl_Free((char *)fields);
        }
        Tcl_Free((char *)rows);
    }
    Tcl_DStringFree(&ds);
    return ok;
}
#endif

int
main(int UNUSED(argc), char **argv)
{
#ifdef HAVE_PTHREAD
    Ns_Thread readers[READERS];
    unsigned int i;
    bool ok;

    Tcl_FindExecutable(argv[0]);
    Nsthreads_LibInit();
    Ns_RWLockInit(&lock);
    Ns_RWLockSetName2(&lock, "rwlock-stats-test", NULL);
    Ns_RWLockWrLock(&lock);
    for (i = 0u; i < READERS; ++i) {
        Ns_ThreadCreate(Reader, NULL, 0, &readers[i]);
    }
    Ns_RWLockUnlock(&lock);
    ok = CheckStats(NS_FALSE);
    for (i = 0u; i < READERS; ++i) {
        Ns_ThreadJoin(&readers[i], NULL);
    }
    ok = CheckStats(NS_TRUE) && ok;
    Ns_RWLockDestroy(&lock);
    if (!ok) {
        fprintf(stderr, "FAIL: inconsistent read/write lock counts\n");
        return EXIT_FAILURE;
    }
    puts("PASS: read/write lock counts");
#else
    (void)argv;
    puts("SKIP: no pthread rwlock statistics");
#endif
    return EXIT_SUCCESS;
}
