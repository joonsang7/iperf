/*
 * iperf, Copyright (c) 2017-2020, The Regents of the University of
 * California, through Lawrence Berkeley National Laboratory (subject
 * to receipt of any required approvals from the U.S. Dept. of
 * Energy).  All rights reserved.
 *
 * If you have questions about your rights to use or distribute this
 * software, please contact Berkeley Lab's Technology Transfer
 * Department at TTD@lbl.gov.
 *
 * NOTICE.  This software is owned by the U.S. Department of Energy.
 * As such, the U.S. Government has been granted for itself and others
 * acting on its behalf a paid-up, nonexclusive, irrevocable,
 * worldwide license in the Software to reproduce, prepare derivative
 * works, and perform publicly and display publicly.  Beginning five
 * (5) years after the date permission to assert copyright is obtained
 * from the U.S. Department of Energy, and subject to any subsequent
 * five (5) year renewals, the U.S. Government is granted for itself
 * and others acting on its behalf a paid-up, nonexclusive,
 * irrevocable, worldwide license in the Software to reproduce,
 * prepare derivative works, distribute copies to the public, perform
 * publicly and display publicly, and to permit others to do so.
 *
 * This code is distributed under a BSD style license, see the LICENSE
 * file for complete information.
 */


#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "iperf.h"
#include "iperf_api.h"

#include "version.h"

#include "units.h"

int test_iperf_set_test_bind_port(struct iperf_test *test)
{
    int port;
    port = iperf_get_test_bind_port(test);
    iperf_set_test_bind_port(test, 5202);
    port = iperf_get_test_bind_port(test);
    assert(port == 5202);
    return 0;
}

int test_iperf_set_mss(struct iperf_test *test)
{
    int mss = iperf_get_test_mss(test);
    iperf_set_test_mss(test, 535);
    mss = iperf_get_test_mss(test);
    assert(mss == 535);
    return 0;
}

/* Check the CLI defaults without opening a data connection. */
static void
test_udp_length(void)
{
    struct {
        char *args[16];
        int expected;
    } cases[] = {
        {{"iperf3", "-c", "127.0.0.1"}, DEFAULT_TCP_BLKSIZE},
        {{"iperf3", "-c", "127.0.0.1", "-u"}, 1200},
        {{"iperf3", "-c", "127.0.0.1", "-u", "-l", "1400"}, 1400},
        {{"iperf3", "-c", "127.0.0.1", "-u", "--search",
          "--max-loss", "1", "--max-bitrate", "30M"}, 1200},
        {{"iperf3", "-c", "127.0.0.1", "-u", "-R", "-P", "2",
          "--search", "--max-loss", "1", "--max-bitrate", "30M"}, 1200},
        {{"iperf3", "-c", "127.0.0.1", "-u", "-R", "-P", "2", "--length", "1200",
          "--search", "--max-loss", "1", "--max-bitrate", "30M"}, 1200},
        {{"iperf3", "-c", "127.0.0.1", "-u", "--search",
          "--max-loss", "1", "--max-bitrate", "30M", "-l", "1400"}, -1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct iperf_test *test = iperf_new_test();
        int argc = 0;
        assert(test != NULL);
        iperf_defaults(test);
        while (cases[i].args[argc])
            argc++;
        int rc = iperf_parse_arguments(test, argc, cases[i].args);
        if (cases[i].expected < 0) {
            assert(rc < 0 && i_errno == IESEARCHLENGTH);
        } else {
            assert(rc == 0);
            assert(iperf_get_test_blksize(test) == cases[i].expected);
        }
        iperf_free_test(test);
    }
}

static void
test_profiles(void)
{
    char *names[] = {"gaming", "streaming", "meeting"};
    for (int i = 0; i < 3; i++) {
        char *args[] = {"iperf3", "-c", "127.0.0.1", "-u", "--profile", names[i], "--search",
                        "--max-loss", "0.3", "--max-bitrate", "45M", NULL};
        for (int argc = 7; argc <= 11; argc += 4) {
            struct iperf_test *test = iperf_new_test();
            assert(test);
            iperf_defaults(test);
            int rc = iperf_parse_arguments(test, argc, args);
            assert(rc == 0);
            const struct search_profile *p = test->profile;
            assert(p && !strcmp(p->name, names[i]));
            assert(test->reverse == (i == 0) && test->bidirectional == (i == 2));
            assert(test->max_bitrate == (argc == 7 ? 100000000 : 45000000));
            assert(test->max_loss == (argc == 7 ? (i == 2 ? 2 : -1) : 0.3));
            assert(p->min_up == (i == 0 ? 0 : i == 1 ? 17e6 : 3.8e6));
            assert(p->min_down == (i == 0 ? 25e6 : i == 1 ? 0 : 3e6));
            assert(p->rtt_ms == (i == 0 ? 80 : i == 1 ? 0 : 150));
            assert(p->strict_rtt == (i == 0));
            assert(p->jitter_ms == (i == 2 ? 40 : 0));
            iperf_free_test(test);
        }
    }
}

int
main(int argc, char **argv)
{
    const char *ver;
    struct iperf_test *test;
    int sint, gint;

    ver = iperf_get_iperf_version();
    assert(strcmp(ver, IPERF_VERSION) == 0);

    test = iperf_new_test();
    assert(test != NULL);

    iperf_defaults(test);

    sint = 10;
    iperf_set_test_connect_timeout(test, sint);
    gint = iperf_get_test_connect_timeout(test);
    assert(sint == gint);

    int ret;
    ret = test_iperf_set_test_bind_port(test);

    ret += test_iperf_set_mss(test);

    iperf_free_test(test);
    test_profiles();
    test_udp_length();

    if (ret != 0)
    {
        return -1;
    }

    return 0;
}
