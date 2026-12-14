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
#include <getopt.h>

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

/*
 *   --profile 파싱 시험 (graphtest의 이주형 시험을 옮김). 연결 없이 옵션 해석 결과만 본다.
 *   프리셋별 방향(-R/--bidir 자동), 기본값(상한 100M, 손실·RTT 기준, UDP 1200바이트),
 *   직접 준 --max-loss·--max-bitrate가 우선하는지, 잘못된 조합이 오류인지 확인한다.
 */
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
            assert(iperf_parse_arguments(test, argc, args) == 0);
            const struct search_profile *p = test->profile;
            assert(p && !strcmp(p->name, names[i]));
            assert(test->reverse == (i == 0) && test->bidirectional == (i == 2));
            assert(test->max_bitrate == (argc == 7 ? 100000000 : 45000000));
            assert(test->max_loss == (argc == 7 ? (i == 2 ? 2 : -1) : 0.3));
            assert(test->max_rtt == (i == 0 ? 80 : i == 1 ? -1 : 150));
            assert(iperf_get_test_blksize(test) == 1200);
            iperf_free_test(test);
        }
    }
    /* 오류: --search 없음, 모르는 이름, -R 같이 씀 */
    char *bad[][9] = {
        {"iperf3", "-c", "127.0.0.1", "-u", "--profile", "gaming", NULL},
        {"iperf3", "-c", "127.0.0.1", "-u", "--search", "--profile", "chess", NULL},
        {"iperf3", "-c", "127.0.0.1", "-u", "--search", "--profile", "gaming", "-R", NULL},
    };
    int bad_errno[] = {IEPROFILE, IEPROFILE, IEPROFILEMODE};
    int bad_argc[] = {6, 7, 8};
    for (int i = 0; i < 3; i++) {
        struct iperf_test *test = iperf_new_test();
        assert(test);
        iperf_defaults(test);
        /* 파싱이 옵션 검사 단계에서 실패하면 getopt의 optind가 남으므로 시험마다 초기화 */
        optind = 0;
        assert(iperf_parse_arguments(test, bad_argc[i], bad[i]) < 0 && i_errno == bad_errno[i]);
        iperf_free_test(test);
    }
}

/*
 *   --live 조합 시험: --search 없이 쓰거나, -J와 같이 쓰면 IELIVE.
 *   (make check는 터미널이 아니므로 --search와 같이 써도 IELIVE. 화면 동작은 손으로 확인)
 */
static void
test_live(void)
{
    char *bad[][10] = {
        {"iperf3", "-c", "127.0.0.1", "-u", "--live", NULL},
        {"iperf3", "-c", "127.0.0.1", "-u", "--search", "--max-loss", "1", "--max-bitrate", "10M", "--live"},
    };
    int bad_argc[] = {5, 10};
    for (int i = 0; i < 2; i++) {
        struct iperf_test *test = iperf_new_test();
        assert(test);
        iperf_defaults(test);
        optind = 0;
        assert(iperf_parse_arguments(test, bad_argc[i], bad[i]) < 0 && i_errno == IELIVE);
        iperf_free_test(test);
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
    test_live();

    if (ret != 0)
    {
        return -1;
    }

    return 0;
}
