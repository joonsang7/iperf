/*
 * iperf_search.c — --search (허용 손실률 기준 UDP 최적 속도 탐색)
 *
 * 목표 속도를 바꿔 가며 시험을 여러 번 실행하고, --max-loss를 만족하는
 * 가장 높은 속도를 고른다 (RFC 2544 처리량 시험 절차).
 * 서버는 시험마다 새 연결을 받는 일반 UDP 시험으로 처리하므로 서버 수정이 필요 없다.
 */
#include <stdio.h>

#include "iperf_config.h"

/* iperf.h는 FILE 등 표준 type을 쓰므로 표준 헤더를 먼저 include */
#include "iperf.h"
#include "iperf_api.h"
#include "iperf_search.h"

int
iperf_search_run(struct iperf_test *test)
{
    /* TODO: 탐색 구현 전 뼈대. 지금은 일반 시험 1회만 실행한다. */
    return iperf_run_client(test);
}
