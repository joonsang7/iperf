/*
 * iperf_probe.h — --max-rtt용 RTT 프로브 (부하 중 왕복 지연 측정)
 *
 * 클라이언트가 시험 중에 작은 UDP 요청을 서버 포트 + 1로 보내고,
 * 서버가 그대로 돌려보내면 왕복 시간을 잰다.
 * 원형: qos-auto/probe.c (이주형) 를 iperf3 안으로 옮긴 것.
 */
#ifndef IPERF_PROBE_H
#define IPERF_PROBE_H

struct iperf_test;

/*
 *   서버 측
 *   iperf_probe_server_start    : 파라미터 교환 뒤, max_rtt를 받은 시험이면 응답 thread 시작.
 *                                 포트를 못 열면 경고만 하고 시험은 계속 (클라이언트가 응답 0으로 알게 됨)
 *
 *   클라이언트 측
 *   iperf_probe_client_start    : TEST_RUNNING에 들어갈 때 프로브 송신 thread 시작
 *   iperf_probe_client_end_load : 부하가 끝난 시점에 송신만 멈춤 (기다리지 않음).
 *                                 부하 없는 결과 교환 중에 보낸 요청이 섞이지 않게
 *   iperf_probe_client_stop     : 남은 응답을 기한까지 기다린 뒤 결과를
 *                                 test->rtt_p95 / rtt_replies에 채운다
 *
 *   공통
 *   iperf_probe_discard         : 결과 없이 thread 종료·포트 닫기 (서버 시험 정리, 오류, test free)
 *   모두 여러 번 불러도 안전 (프로브가 없으면 아무것도 안 함)
 */
void iperf_probe_server_start(struct iperf_test *test);
void iperf_probe_client_start(struct iperf_test *test);
void iperf_probe_client_end_load(struct iperf_test *test);
void iperf_probe_client_stop(struct iperf_test *test);
void iperf_probe_discard(struct iperf_test *test);

#endif
