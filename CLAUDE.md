# CLAUDE.md — iperf3 기능 확장 프로젝트 (joonsang7/iperf)

이 파일은 Claude Code가 이 저장소에서 작업할 때 먼저 읽는 **팀 공용** 프로젝트 안내서다 (git으로 공유, 수정은 PR로).
개인 설정·메모는 각자 `CLAUDE.local.md`에 둔다 (`.gitignore` 대상, Claude Code가 이 파일 뒤에 이어서 읽음).
작성: 2026-11-27, 갱신: 2026-12-14 (`--max-rtt`·프로브 완료, `--profile`·결과 막대 표·`--live` 이식, 미정 항목 정리), 기준 소스: esnet/iperf master 3.22+ (커밋 1983984, 2026-11-19).
줄 번호는 참고용이다. 버전에 따라 어긋나므로 항상 `grep -n`으로 실제 위치를 확인할 것.

---

## 1. 프로젝트 개요

- 수업: 홍익대 소프트웨어융합학과 오픈소스소프트웨어 기말 프로젝트 (2인 팀: 이준상, 이주형)
- 과제 조건: C/Linux 시스템 프로그램 오픈소스에 기능을 기여. 평가 기준은 난이도, 인기, 기여도(코드 줄 수)
- 저장소: `joonsang7/iperf` (esnet/iperf의 fork). 원격 `origin` = joonsang7/iperf, `upstream` = esnet/iperf
- 개발 환경: AWS EC2 Ubuntu, 레포 경로 `~/iperf`. VS Code Remote SSH 또는 터미널 SSH로 접속
- 주제 한 줄: iperf3가 "얼마나 빠른가"뿐 아니라 "실시간 서비스를 얼마까지 안정적으로 돌릴 수 있는가"에 답하게 만든다

### 교수님 피드백 (2026-11-10) — 설계 판단의 기준
- "부하 중 지연 측정은 이미 있는 기능 아니냐", "CSV는 리다이렉션이면 되지 않냐", "AI로 금방 할 규모 같다"
- 그래서 **iperf를 여러 번 호출하는 래퍼/스크립트 방식은 피한다.** 핵심 기여는 iperf 내부 수정:
  하나의 시험(연결) 안에서 전송 중에 서버→클라이언트 중간 보고를 받고 속도를 바꾸는 것

### 기능 1 정의 (1차 회의 2026-11-19 확정)
**허용 손실률(+지연 기준)을 만족하는 최적의 UDP 전송 속도를 자동으로 찾는다.**
- 입력: 허용 손실률, 시험 속도 상한 (+이후 지연 기준)
- 동작(회의안): 여러 목표 속도를 각각 3회 측정, 합격·불합격이 갈리는 구간은 중간 속도도 시험 (RFC 2544 처리량 시험 절차와 같음)
- 결과: 합격 후보 중 실제 수신 처리량 중앙값이 가장 큰 후보를 골라, 목표 송신률과 실제 수신 처리량을 함께 출력
- 역할: 이준상 — 누구든 쉽게 쓰는 명령어 옵션 (상한·지연 기준 옵션 포함) / 이주형 — (팀원이 채울 것)
- **UDP 1번 기능을 먼저 완성**하고 TCP 확장은 이후 (탐색 로직을 TCP가 재사용하므로)

### 옵션 세트 (2026-12-01 확정)
```bash
./src/iperf3 -c 서버 -u --search --max-loss 1 --max-bitrate 100M
```
| 옵션 | 뜻 | 값 | 상태 |
|---|---|---|---|
| `--search` | 탐색 모드 켜기 (명시적 스위치) | 없음 | **완료** |
| `--max-loss #` | 합격 기준: 허용 손실률 (%) | 0~100, 소수 가능 | **완료** |
| `--max-bitrate #[KMG]` | 탐색 범위: 시험할 최대 속도 (상한) | `-b`와 같은 형식 (`unit_atof_rate`) | **완료** |
| `--max-rtt #` | 합격 기준: 허용 지연 RTT p95 (ms), 부하 중 별도 UDP 프로브로 측정 | 0보다 크고 10000 이하, 소수 가능 | **완료** (C단계) |
| `--profile NAME` | 사용 목적별 탐색 프리셋: `gaming`, `streaming`, `meeting` (방향·기준·상한 자동) | 이름 | **완료** (E단계) |
| `--live` | 탐색 중 실시간 터미널 화면 (0.2초 속도 그래프, 직전 시험 결과, 시험 기록 표) | 없음 | **완료** (F단계, PR #17·#19) |
- 상한은 `-b` 재사용이 아니라 **새 옵션**: `-b`("이 속도로 보내라")의 뜻을 바꾸지 않고, 기존 사용자에게 영향 없음
- 이름 규칙: 소문자+하이픈, 속도는 iperf3 용어인 `bitrate`, 기준은 `max-` 접두어. iperf3 기존 긴 옵션과 겹치지 않음을 확인함
- 손실률 실무 기준: 보통 0.1~1%. 10%는 실사용 기준으로는 느슨함(시연용)

### 옵션 조합 규칙 (모든 옵션을 읽은 뒤 검사)
| 상황 | 처리 |
|---|---|
| `--search`인데 `-u` 없음 | 오류 |
| `--search`인데 `--max-loss` 또는 `--max-bitrate` 없음 | 오류 (필수) |
| `--max-loss`/`--max-bitrate`만 있고 `--search` 없음 | 오류 (IESEARCHONLY 44, "requires --search") |
| `--max-rtt`만 있고 `--search` 없음 | 오류 (IESEARCHONLY, 문구에 `--max-rtt` 추가) |
| `--search`인데 `--max-rtt` 없음 | 허용 (손실·수신률 기준만으로 탐색, 지금 동작 그대로) |
| `--max-rtt` 범위 밖 / 숫자 아님 | 오류 (IEMAXRTT 48, 범위 0 초과 10000 ms 이하) |
| `--max-loss` 범위 밖 / 숫자 아님 | 오류 (구현됨) |
| 서버(`-s`)에서 사용 | 오류 (client_flag, 구현됨) |
| `--search`와 `-b` 동시 사용 | 오류 (IESEARCHBITRATE 45) — `-b`의 뜻이 탐색과 충돌, 상한은 `--max-bitrate` |
| `--search`와 `-R` 동시 사용 | 허용 (내려받기 방향 탐색, 손실은 수신 측인 클라이언트 값 사용) |
| `--search`와 `--bidir` 동시 사용 | 오류 (IESEARCHBIDIR 47) — 양방향 판정 규칙이 없어서 막음. 규칙을 정하면 풀 수 있음 |
| `--profile`인데 `--search` 없음, 모르는 이름, 두 번 사용 | 오류 (IEPROFILE 50) |
| `--profile`과 `-R`·`--bidir`·`-n`·`-k`·`-F` 또는 `-t 0` | 오류 (IEPROFILEMODE 51) — 프리셋이 방향을 정함 (gaming → `-R`, meeting → `--bidir`). 시간 기준 시험만 |
| `--profile`인데 `--max-loss`·`--max-rtt`·`--max-bitrate` 없음 | 허용 — 프리셋 값 사용 (상한 기본 100M). 직접 주면 직접 준 값이 우선 |
| `--profile`인데 `-l` 없음 | UDP 페이로드 1200바이트 (`-l`을 주면 그 값). 일반 UDP 시험 기본값은 바꾸지 않음 |
| `--live`인데 `--search` 없음, 또는 `-J`·`--logfile`·리다이렉션(터미널 아님) | 오류 (IELIVE 52) — 화면을 제자리에서 다시 그리므로 파일 출력이면 깨짐 |
| 옵션 미사용 | 원래 iperf3와 완전히 동일 |

### 기능 2·3 (팀원·이후)
| 기능 | 내용 |
|---|---|
| 2 | 부하 단계별 응답 지연 분석 (별도 UDP 프로브 RTT, TCP·UDP 공통). 프로브는 `--max-rtt`와 공유, iperf3 내부로 이식 (C단계) |
| 3 | 같은 조건 설정 변경 전후 비교 (여유 시) |

### 실험으로 확인한 사실 (설계 근거)
- `tc netem rate 50mbit`(기본 큐 limit 1000)에서 UDP 80M 송신 → **손실 0%, 마지막 패킷 약 3초 지연**. 손실만 보는 탐색은 틀린 답을 낸다 → RTT 기준 필요
- 같은 조건에서 `limit 50`이면 60M 손실 12%, 80M 손실 34%
- TCP 최대 부하 중 ping RTT 0.08 ms → 약 450 ms, iperf3 출력은 49.8 Mbit/s·Retr 0으로 "정상"처럼 보임

---

## 2. 작업 규칙 (반드시 지킬 것)

### Git
- `master`는 보호됨: **PR + 승인 1명 필수**. master에 직접 커밋/푸시하지 말 것
- 기능별 브랜치 사용 (예: `feature/max-loss`, `feature/search`, 문서는 `docs/...`). master를 `git pull`한 뒤 새 브랜치에서 시작
- PR의 base repository는 반드시 **`joonsang7/iperf`** (기본값이 esnet/iperf로 잡힐 수 있음. 원본으로 보내지 말 것)
- `git add -A` / `git add .` 금지. 바꾼 소스 파일만 지정해서 add (빌드 산출물 혼입 방지)
- 커밋 메시지는 **한국어**, 옵션 이름 등 식별자는 영어 그대로. 예: `--max-loss 옵션 추가 (파싱, 값 검사, 서버 전달)`
- 단계마다 작게 커밋

### 코드
- 새 옵션을 **안 쓰면 원래 iperf3와 완전히 동일하게 동작**해야 한다 (출력 형식 포함)
- 확인용 `printf("[debug] ...")`는 커밋 전에 반드시 제거 (`-J` JSON 출력이 깨짐)
- `struct iperf_test`에 필드를 추가하면 **`iperf_defaults()`와 `iperf_reset_test()` 두 곳 모두 초기화**
  (서버는 프로세스가 계속 살아 있고 `test`를 재사용하므로 reset을 빠뜨리면 이전 클라이언트 값이 남음)
- 클라이언트 값을 서버가 알아야 하면 `send_parameters()` / `get_parameters()`에 **같은 key**로 추가
- 옵션 간 조합 검사는 `switch` 안이 아니라 **모든 옵션을 읽은 뒤**에 한다 (옵션 순서 무관하게 동작)
- 오류 처리 관례: `i_errno = IE...; return -1;` → main()이 `iperf_strerror()`로 문구 출력
- 리눅스(EC2)에서 빌드·시험한다. `tc netem`, `TCP_INFO` 상세 항목 등 리눅스 전용 기능에 의존

### 주석 스타일 (팀원도 소프트웨어 전공)
- 한국어로 쓰되 **기술 용어는 정확한 용어**를 쓴다: return, NULL, pointer, JSON 객체, struct, thread 등 (영어 그대로도 OK)
- "무엇"보다 "왜"를 쓴다. 짧게
- 여러 항목 설명은 `이름 : 설명` 형태로 `:` 위치를 공백으로 세로 정렬
- 원본 iperf 주석은 영어이므로, upstream PR용 코드는 영어로 바꿀 수 있게 간결히
- 예:
```c
        /*
         *   클라이언트가 보낸 --max-loss 값을 서버 설정에 저장한다.
         *   j                             : 클라이언트에게 받은 JSON 객체 (cJSON *)
         *   iperf_cJSON_GetObjectItemType : key·type이 맞는 항목의 포인터를 return, 없으면 NULL
         *   j_p->valuedouble              : 찾은 항목의 double 값
         *   max_loss 항목이 없으면(클라이언트가 옵션 안 씀) 기본값 -1(꺼짐) 유지.
         *   key "max_loss"는 클라이언트 측(send_parameters)과 같아야 한다.
         */
```

### 설명 스타일 (공통)
- 결론 먼저, 짧게. 추측과 확인한 사실을 구분
- 명령은 어디서 실행하는지(EC2 터미널 / 로컬 터미널 / GitHub 웹) 명시
- 개인별 설명 선호는 각자 `CLAUDE.local.md`에

---

## 3. 빌드·실행·시험

```bash
cd ~/iperf
make                                      # 빌드 (최초 1회는 ./configure)
./src/iperf3 -s                           # 탭 1: 서버 (직접 빌드한 버전은 반드시 ./src/ 붙임)
./src/iperf3 -c 127.0.0.1 -u -b 10M -t 2  # 탭 2: 클라이언트
./src/iperf3 -c 127.0.0.1 -u -b 10M -t 1 --max-loss 1 -d   # -d: 상태 전이와 파라미터 JSON 출력
```
- 그냥 `iperf3`는 시스템 버전(/usr/bin)이라 수정 사항이 반영되지 않음
- 서버에는 `-u` 같은 클라이언트 옵션을 붙이지 않음 (클라이언트가 파라미터로 알려줌)

### tc로 병목 만들기 (루프백, SSH에 영향 없음)
```bash
sudo tc qdisc add dev lo root netem rate 50mbit            # 큰 큐 (지연으로 나타남)
sudo tc qdisc change dev lo root netem rate 50mbit limit 50 # 작은 큐 (손실로 나타남)
sudo tc qdisc del dev lo root                               # 반드시 해제
```
- 지연 관찰: 다른 탭에서 `ping -i 0.2 127.0.0.1`

### 유의 사항
- EC2 디스크가 작다(약 6.6 GB, 86% 사용 이력). 빌드 전 `df -h /` 확인. `doxygen-out/`은 .gitignore 대상
- `Doxyfile`이 레포에 있음 (`doxygen Doxyfile` → `doxygen-out/html`)

---

## 4. 완료한 작업: `--max-loss` 옵션 추가 (1~4단계, 이준상)

브랜치 `feature/max-loss` (PR #3으로 master에 병합), 커밋 메시지 `--max-loss 옵션 추가 (파싱, 값 검사, 서버 전달)`.
`git diff --stat`: 5 files, +84 lines (주석 제외 코드 약 30줄), 삭제 0줄.
**동작(속도 탐색)은 아직 없음.** 값을 읽고, 검사하고, 서버까지 전달만 한다.
변경 내용 확인: `git show feature/max-loss` 또는 `git log -p master..feature/max-loss`

| 파일 | 추가 내용 |
|---|---|
| `src/iperf_api.h` | `#define OPT_MAX_LOSS 36` (OPT_GSRO 35 다음), 오류 번호 `IEMAXLOSS = 41` (IEBADDSCP 40 다음) |
| `src/iperf_error.c` | `case IEMAXLOSS:` 문구 "--max-loss must be between 0 and 100 and requires UDP (-u)" |
| `src/iperf.h` | `struct iperf_test`에 `double max_loss;` (bidirectional 다음, 음수 = 꺼짐) |
| `src/iperf_api.c` | `iperf_defaults()`: `testp->max_loss = -1;` / `iperf_reset_test()`: `test->max_loss = -1;` |
| `src/iperf_api.c` | `longopts`: `{"max-loss", required_argument, NULL, OPT_MAX_LOSS}` |
| `src/iperf_api.c` | `case OPT_MAX_LOSS:` strtod로 변환, 0~100 검사, `test->max_loss` 저장, `client_flag = 1` |
| `src/iperf_api.c` | 파싱 후 검사(`if (!rate_flag)` 다음): `max_loss >= 0 && protocol->id != Pudp` → IEMAXLOSS |
| `src/iperf_api.c` | `send_parameters()`: `max_loss >= 0`이면 `cJSON_AddNumberToObject(j, "max_loss", ...)` |
| `src/iperf_api.c` | `get_parameters()`: `"max_loss"` cJSON_Number가 있으면 `test->max_loss`에 저장 |
| `src/iperf_locale.c` | 도움말 1줄 `--max-loss #  UDP only: maximum acceptable packet loss (%%).` + `/* TODO: 속도 탐색 완성 후 합격 기준 설명 추가 */` |

### 검증 완료 항목
- `--help`에 표시
- TCP에서 사용 / 범위 밖(150) / 숫자 아님(abc) → IEMAXLOSS 오류
- 서버(`-s`)에서 사용 → "client only" 오류
- `--max-loss 1 -u` (옵션 순서 반대)도 정상
- 서버가 값을 받음, 다음 시험에서 -1로 초기화됨
- 옵션 미사용 시 기존 동작 동일

---

## 5. 코드 지도 (옵션·제어 흐름 관련)

| 역할 | 위치 (참고 줄) |
|---|---|
| 프로그램 시작, 서버 무한 루프 + `iperf_reset_test()` | `main.c` 112~124, 169~185 |
| 프로토콜 함수 묶음 등록, 기본 TCP | `iperf_defaults()` `iperf_api.c` 3434, UDP 등록 3522~3536 |
| 옵션 파싱 (`longopts`, `getopt_long`, switch) | `iperf_parse_arguments()` `iperf_api.c` 1102~ |
| 프로토콜 선택 | `set_protocol()` `iperf_api.c` 898 |
| 파라미터 교환 | `send_parameters()` 2426 / `get_parameters()` 2544 |
| 상태 값 정의 | `iperf_api.h` 112~129 (TEST_START 1 ~ IPERF_DONE 16, ACCESS_DENIED -1, SERVER_ERROR -2) |
| 상태 송신 | `iperf_set_send_state()` `iperf_api.c` 2064 — **자기 test->state도 바꿈 (주의)** |
| 클라이언트 제어 메시지 처리 | `iperf_handle_message_client()` `iperf_client_api.c` 322, select 처리 743 |
| 서버 제어 메시지 처리 | `iperf_handle_message_server()` `iperf_server_api.c` 239, select 처리 773 |
| 상태+추가 데이터 선례 | 클라이언트의 `SERVER_ERROR` 처리: 상태 1바이트 뒤 `Nread`로 int32 두 개 (`iperf_client_api.c` 약 412~417) |
| 스트림 송수신 함수 포인터 | `sp->snd = test->protocol->send` `iperf_api.c` 5053 |
| 송신 스레드 루프 | `iperf_send_mt()` 2192, `sp->snd(sp)` 2233 |
| 속도 제한 | `iperf_check_throttle()` `iperf_api.c` 2077 |
| UDP 손실 집계 | `iperf_udp_recv()`의 `sp->cnt_error` `iperf_udp.c` 182 |
| 1초 구간 손실 계산 | `iperf_stats_callback()` `iperf_api.c` 3893, `interval_cnt_error`, `interval_packet_count` 3964~3970 |
| 스트림 스레드 생성 | `pthread_create` `iperf_client_api.c` 765, `iperf_server_api.c` 971 |

---

## 6. 앞으로 할 작업

각 단계는 "완료 기준"을 만족하면 커밋. 단계 시작 전에 관련 코드를 실제로 읽고 줄 번호를 확인할 것.

**순서 (2026-12-01 결정)**: 회의안(반복 측정)을 iperf3 안에서 먼저 완성 → 확실한 결과물 확보 → 그다음 한 연결 안에서 탐색하도록 개선.
아래 A~D가 먼저, 그 뒤의 "개선 단계"(기존 2~3단계 설계 메모)가 나중이다.

### A. `--search`, `--max-bitrate` 옵션 추가 — **완료 (2026-12-12, `feature/search`)**
- `--max-loss` 때와 같은 경로: `iperf_api.h` OPT 번호(37, 38 — 실제 마지막 번호 확인), `iperf.h` 필드(`int search;`, `iperf_size_t max_bitrate;` 등), `iperf_defaults()`·`iperf_reset_test()` 초기화, `longopts`, `case`, 도움말
- `--max-bitrate` 값은 `unit_atof_rate(optarg)`로 변환 (`case 'b'` 참고)
- 위 "옵션 조합 규칙" 표의 검사를 파싱 후에 구현. 오류 번호는 필요 시 추가 (IEMAXLOSS 다음 번호)
- 서버 전달 필요 여부 판단: 반복 측정 방식에서는 서버가 탐색을 몰라도 됨 (각 시험이 일반 UDP 시험) → 우선 클라이언트 전용
- 완료 기준: `--help` 표시, 조합 규칙 표의 모든 오류 케이스 확인, 옵션 미사용 시 동작 동일

### B. 반복 측정 탐색 (회의안, RFC 2544 절차) — iperf3 내부 구현 — **완료 (2026-12-12, `feature/search`)**
- 구현: `src/iperf_search.c`의 `iperf_search_run()`. 시험마다 새 test를 만들어 같은 argv로 다시 파싱 → `iperf_run_client()` 1회 → iperf 자체 JSON 요약(`end.sum_sent`, `end.sum_received`)에서 송신률·수신률·손실률을 읽음. 서버 수정 없음. 시험 사이 1초 대기, 시험 실패 시 2회 재시도
- **회의안에서 바뀐 점 (12/12, 실험 근거는 발표 자료 메모 "발견한 문제 2가지와 보완")**
  - 경계 보강: 중간 속도 1번 → **이분 탐색 반복** (합격·불합격 차이가 **불합격 속도의 5%** 이하가 될 때까지). 후보 간격 25%라 실제보다 낮은 값(37.5M, 실제 한계 약 48.5M)을 고르던 문제
  - 종료 기준 변경 (12/13, `feature/search-stop`): 처음엔 "상한의 5%"였으나, 상한이 실제 한계보다 훨씬 크면(상한 1G, 2M 병목) 50M 단위에서 멈춰 합격 후보 없이 끝남 → 불합격 속도(hi)의 5%로 변경. 합격이 없으면 반씩 내려가며 하한 100 Kbit/s(`SEARCH_MIN_BITRATE`)에서 멈춤, 후보 최대 24개(`SEARCH_MAX_CANDS`). 실측: 2M 병목·상한 1G 합격 없음 → 2.01M, 50M 병목·상한 100M 46.88M → 48.44M(후보 1개 증가)
  - 판정: 손실 검사에 **수신률 검사** 추가. 수신 처리량 < 송신률 × (1 − 손실률) × 0.98 이면 FAIL `(rate)`. 짧은 시험·큰 큐에서 넘친 패킷이 버려지지 않고 큐에 쌓여 손실 0%로 보이는 과부하 속도를 합격시키던 문제
  - 수신률 검사 여유 변경 (12/13, `feature/search-recv-tol`, `SEARCH_RECV_TOL`): 처음엔 × 0.95(5%)였으나, 큰 큐에서 실제 한계보다 3% 높은 50M이 손실 0%·수신률 97%로 통과 → 30초 사용 시 지연 약 460 ms, 손실 2.3%. 0.98(2%)로 바꾼 뒤 큰 큐 20/50/100M 모두 실제 한계의 99.8% 선택, 작은 큐·병목 없음 결과 변화 없음. 송신률 HOLD 검사(±5%, `SEARCH_RATE_TOL`)는 그대로. 한계: 2% 미만 과부하는 못 잡음(근본 해결은 지연 기준), `-t 2` 이하를 직접 주면 실제 네트워크에서 정상 속도가 FAIL `(rate)`될 수 있음
  - FAIL 이유 `(loss)`/`(rate)` 출력, `-J`에는 `{"search": {...}}` 객체(후보별 시험 기록, `fail_reason`, 선택 결과)
- 검증 결과 (`tc rate 50mbit`, `--max-loss 1 --max-bitrate 100M`): 작은 큐 `-t 2`·`-t 1`, 큰 큐 `-t 2` → 모두 50M, `-t 1 -l 1400` → 46.88M
- 루프백 실험 주의: 루프백 MTU 65536이라 UDP 패킷이 약 32 KB → netem `limit 50`(패킷 수 기준) 큐가 약 0.26초 분량이 됨. 실제 망과 비슷하게 하려면 `-l 1400`
- (아래는 구현 전 설계 메모, 기록용)
- 클라이언트에서 `--search`이면 일반 시험 1회 대신 **시험을 여러 번 연속 실행**: 목표 속도 설정 → 시험 → receiver 손실률 확인 → 다음 속도 결정
- 후보: 상한의 25·50·75·100%를 각 3회 → 합격·불합격이 갈리는 인접 구간의 중간 속도 3회 → (첫 후보 실패 시 그 절반)
- 합격: 3회 모두 receiver 손실 ≤ `--max-loss`. 실제 송신률이 목표의 ±5% 밖이면 판정 보류
- 선택: 합격 후보 중 수신 처리량 중앙값 최대
- 구현 위치 후보: `main.c`의 `run()` 클라이언트 경로 또는 `iperf_client_api.c`에서 `iperf_run_client()`를 루프로 호출하고 사이에 test 상태 초기화. 서버는 이미 연속 시험을 처리하므로(`iperf_reset_test` 루프) 서버 수정 불필요할 가능성 큼 — 확인할 것
- 시험 후 클라이언트가 서버의 손실 결과를 어디서 읽는지 확인 (`get_results()`가 서버 결과를 스트림 구조체에 반영하는 필드). 시험 사이 상태 초기화 누락 주의
- 참고 프로토타입: `qos-lab/scan.c` (libiperf 바깥 호출 버전, 같은 알고리즘. 저장소 밖 이준상 보유 — 없으면 요청)
- 출력 예:
```
target 25.0 Mbit/s  1/3  sent 25.0  received 25.0  loss 0.00%
...
  PASS  median received 24.98 Mbit/s
Selected target 47.5 Mbit/s; median received 47.2 Mbit/s (loss <= 1%)
```
- 완료 기준: `tc ... rate 50mbit limit 50`에서 약 50M 근처 선택, 같은 조건 3회 결과 비슷, `-J` 출력에도 결과 포함
- 도움말 TODO 3줄(합격 기준 설명) 이 단계에서 추가

### C. `--max-rtt` 지연 기준 (12/14 확정: 프로브 RTT 방식)
- 별도 UDP 프로브로 부하 중 RTT p95 측정. 팀원 `qos-auto/probe.c`(12바이트 요청, 75 ms 간격, 응답 기한 500 ms)를 **iperf3 안으로 이식** — `qos` 같은 바깥 프로그램 방식은 최종 결과물이 아님 (8장)
- 역할 (12/14)
  - 이준상 : `--max-rtt` 옵션(파싱·검사·도움말), 조합 검사, `--search` 판정 연결(`src/iperf_search.c`),
             프로브 이식(`src/iperf_probe.c`, 12/14 팀원 동의로 담당 변경. 원형은 이주형 `qos-auto/probe.c`)
  - 이주형 : 이후 `--profile` 등 (12/14 변경, 세부는 팀 결정)
- 접점 (12/14 확정, 판정 쪽 구현 `feature/max-rtt`)
  - `struct iperf_test` 필드 (클라이언트 측, `iperf_defaults()`·`iperf_reset_test()`에서 -1, -1, 0으로 초기화)
    - `double rtt_p95`      : 부하 중 RTT p95 (ms). 측정 못 했거나 응답이 판정하기에 모자라면 -1
    - `double rtt_idle_p95` : 부하 전(무부하) RTT p95 (ms). 없으면 -1 (`--profile`, 늘어난 지연 계산용)
    - `int rtt_replies`     : 부하 중 받은 프로브 응답 수
  - 프로브 쪽: 시험 1회(`iperf_run_client()`)가 끝나기 전에 위 3개를 채운다. "모자람" = 워밍업 뒤 요청 10개 미만 또는 응답률 95% 미만(`qos-auto`와 같음) → `rtt_p95 = -1`. `rtt_idle_p95`는 아직 측정 안 함(-1, `--profile`에서 필요하면 추가)
  - 판정 쪽은 getter로만 읽는다: `iperf_get_test_rtt_p95()`, `iperf_get_test_rtt_idle_p95()`, `iperf_get_test_rtt_replies()`
- 판정 (`--max-rtt`를 줬을 때만, `src/iperf_search.c`)
  - RTT p95 > `--max-rtt` → FAIL `(rtt)`
  - `rtt_p95` -1이고 응답 있음 → HOLD `(rtt)`
  - 응답 0 (구버전 서버, 포트 막힘) → `IERTTPROBE`(49)로 탐색 중지. 기준을 조용히 빼면 잘못된 답이 나오므로
  - `-J`: `max_rtt`, 시험별 `rtt_p95_ms`·`rtt_replies`, `fail_reason`/`hold_reason` `"rtt"`. `--max-rtt`를 안 쓰면 출력·`-J` 모두 기존과 같음
- 프로브 포트 (12/14 확정): **서버 포트 + 1** (기본 5202, `-p`를 따라감, `qos-auto`와 같은 번호). 5201은 UDP 시험 때 서버의 데이터 수신 소켓이라 프로브가 섞임
  - 서버는 파라미터에 key `"max_rtt"`(클라이언트가 `--max-rtt`를 쓰면 `send_parameters`가 보냄, 구현됨)가 있는 시험 동안만 포트를 열고 시험이 끝나면 닫는다. 응답은 제어 연결의 클라이언트 IP에만
  - 옵션을 안 쓰면 포트가 안 열려 기존 iperf3와 동일. 실제 네트워크 시험은 EC2 보안 그룹에서 UDP 5202 허용 필요
- 프로브 구현 (12/14, `feature/max-rtt`, `src/iperf_probe.c`): 12바이트 요청 75 ms 간격, 응답 기한 500 ms. 클라이언트는 TEST_RUNNING에서 송신 시작, 부하 종료 시 송신 중지, 결과 교환 뒤 남은 응답을 기다려 결과를 채움. 서버는 `cleanup_server`에서 포트를 닫음
- 완료 기준: 큰 큐(`tc rate 50mbit`, limit 기본)에서 손실 0%여도 RTT 기준으로 50M 근처 선택 (지난 실험: 80M 손실 0%, 3초 지연)
  - 결과 (12/14, `--max-loss 1 --max-bitrate 100M --max-rtt 50 -l 1400`): 48.44M 선택, 50M은 RTT p95 286 ms. 상한 49.5M에서는 수신률 검사를 통과(0.980)한 과부하를 RTT p95 191 ms로 FAIL `(rtt)` → 47.95M

### E. `--profile` 사용 목적별 탐색 — **완료 (2026-12-14, `feature/profile`)**
- 원형: graphtest 브랜치(이주형, 커밋 8857d1b). db0b432(PR #7) 기준이라 이후 master(종료 기준·수신률 2%·`--max-rtt`·프로브)와 충돌이 커서 이준상이 master 위로 이식 (12/14)
- 프리셋 (`src/iperf_search.c`의 `search_profiles[]`, 출처는 같은 곳 주석)

  | 프리셋 | 방향 | 기준 |
  |---|---|---|
  | gaming | 다운로드 (`-R`) | 25 Mbit/s 이상, RTT p95 80 ms 미만 (GeForce NOW 1080p60) |
  | streaming | 업로드 | 17 Mbit/s 이상 (YouTube Live H.264 1080p60) |
  | meeting | 양방향 (`--bidir`) | 업 3.8·다운 3 Mbit/s 이상, RTT p95 150 ms·지터 40 ms·손실 2% 이하 (Zoom) |
- 판정 추가: 양방향이면 다운로드 손실·수신률(2% 여유)·송신률(HOLD), 지터(두 방향 중 큰 값), 서비스 최소 처리량 FAIL `(upload)`/`(download)`. 최소 처리량 FAIL은 망 문제가 아니라 시험 부하가 낮은 것이므로 이분 탐색에서 합격처럼 위로 올라간다
- 결과: 보고서 SUITABLE(합격 후보 있음) / INCONCLUSIVE(HOLD 있음 또는 상한 < 요구량) / UNSUITABLE. `-J`에 `profile`, `direction`, `status`, `recommendations`(이유별 근거·조치)
- RTT는 graphtest의 `qos echo`(IPv4 5202 고정) 대신 내장 프로브(C단계) 사용
- 옮기지 않은 것: 실시간 터미널 그래프(0.2초), `QOS_EVENTS`, 모든 UDP 시험 기본 1200바이트, `--search`의 `-l` 1200 제한, `qos-auto` 변경·`TERMINAL.md`·`terminal.sh`
- 공통 변경: 시험이 재시도까지 실패하면 탐색 중지 대신 그 후보만 HOLD `(error)`, 재시도 대기 1·3·5초. 첫 시험부터 실패하면 기존처럼 오류. 루프백 `tc` 병목에서 양방향 100M 과부하면 제어 연결이 끊기는데(`--profile` 없는 원래 `--bidir`에서도 재현), 이때 탐색이 멈추던 문제
- 검증 (루프백): 병목 없음 세 프리셋 SUITABLE. `tc rate 20mbit`에서 streaming 19.53M SUITABLE, gaming UNSUITABLE(다운로드 5.7M 부족), meeting 방향별 9.375M SUITABLE. `make check` 5/5(`t_api`에 프리셋 파싱 시험), ASan 0
- 할 것: 실제 네트워크(맥북 ↔ EC2, UDP 5202 허용됨)에서 세 프리셋 확인

### F. 결과 막대 표·`--live` 실시간 화면 — **완료 (2026-12-14, `feature/search-graph`, PR #17 병합)**
- 원형: graphtest 브랜치(이주형, 8857d1b)의 `search_print_chart()`·`search_draw()`. 이준상이 master로 이식 (12/14)
- 결과 막대 표: `--search`가 끝나면(텍스트 출력, `--profile` 아님) 후보를 **목표 속도 순**으로 받은 속도 막대, 최대 손실 막대(기준선 `|`), 판정과 이유, 선택 `*`. 색은 터미널이고 `NO_COLOR`가 없을 때만. `-J`·`--profile` 출력은 그대로. `--live`를 써도 실시간 화면(DONE) 아래에 이어서 출력 (12/14, PR #19. 처음엔 graphtest처럼 생략했으나 실시간 화면만으로는 후보별 최종 비교가 안 보임)
- `--live` (`OPT_LIVE` 41, `IELIVE` 52): 시험 test를 `--json-stream`(full output)·보고 간격 0.2초로 돌려 interval 이벤트마다 화면을 다시 그림. 화면 상태는 `iperf_search.c`의 `search_live` 하나 (시험마다 test를 새로 만들기 때문)
- graphtest와 다른 점: 실시간 화면은 `--live`일 때만(graphtest는 `--search`면 자동), RTT는 내장 프로브 결과(시험 끝에 한 번), 막대 표는 시험 순서 대신 속도 순, `QOS_EVENTS`·`qos-auto/terminal.c`·`terminal.sh`는 옮기지 않음(iperf3 바깥 프로그램)
- 측정 영향 검사 (루프백, 같은 조건에서 `--live` 없음/있음 번갈아 3회씩, 시험 330회, 임시 기록 코드는 커밋 안 함)

  | 조건 | 선택 속도 (없음 / 있음) | CPU (시험 1회) |
  |---|---|---|
  | 50M 작은 큐 `-l 1400 -t 2` | 48.44 ×3 / 48.44 ×3 | 거의 같음 |
  | 50M 큰 큐 + `--max-rtt 50` | 48.44 ×3 / 48.44 ×3 | 거의 같음 |
  | 병목 없음, 상한 4G (송신 CPU 한계) | 2250/2312.5/2250 vs 2250 ×3 | 2.001 → 2.003 s |
  - 속도별 손실·수신률 차이는 오차 범위, RTT p95 차이는 방향 없음. 전송은 별도 스레드라 화면 그리기가 전송을 막지 않음
  - 한계: 루프백만 확인. 느린 SSH 터미널에서는 확인 안 함
- 업로드 방향의 0.2초 그래프는 보내는 속도라 거의 평평하다. 받는 쪽 손실은 시험이 끝나야 알 수 있음 (`-R`일 때만 받는 속도가 실시간)
- 검증: `make check` 5/5(`t_api`에 `--live` 조합 시험), ASan 0(작은 화면 60×12 포함)

### D. 검증·정리
- 조건별 결과 표(병목 20/50/100 Mbit × 큐 크게/작게), Doxygen 주석, PR(한국어)

---

### 개선 단계 (B·C 완료 후): 한 연결 안에서 탐색
아래 2~5단계 설계 메모는 "시험을 새로 시작하지 않고 전송 중에 속도를 바꾸는" 개선판을 위한 것이다. 탐색 시간 단축과 교수님 지적(스크립트로 되지 않냐) 대응이 목적. B의 반복 측정 결과와 소요 시간을 비교해 발표 근거로 쓴다.

### 2단계. 서버 → 클라이언트 1초 손실 보고 (가장 어려운 고비)
목표: UDP 시험 중 클라이언트가 1초마다 서버 측 손실을 받아 출력.

설계 메모:
- 새 상태 값 정의 (예: `#define LOSS_REPORT 30`). 기존 값과 겹치지 않게 `iperf_api.h` 확인
- 메시지 형식: `[상태 1바이트][interval_packets][interval_lost]`. 정수는 network byte order(`htonl`/`ntohl`, 64비트면 변환 함수 확인). `SERVER_ERROR` 선례를 따름
- 보낼 시점: 서버에서 `iperf_stats_callback()`이 구간 값을 계산한 직후, `test->max_loss >= 0`이고 UDP이며 서버가 수신 측일 때만
- **함정 1**: `iperf_set_send_state()`는 송신 측 자신의 `test->state`를 바꾼다. 보고용으로 그대로 쓰면 서버 상태 머신이 깨진다 → 상태를 바꾸지 않고 `Nwrite`로 직접 쓰는 별도 함수를 만들 것
- **함정 2**: `iperf_handle_message_client()`는 읽은 바이트를 바로 `test->state`에 덮어쓴다. `LOSS_REPORT`를 받으면 payload를 읽은 뒤 **이전 상태(TEST_RUNNING)로 복구**해야 함
- 스레드 문맥 확인: 통계·보고 콜백이 어느 스레드에서 도는지(타이머가 메인 select 루프에서 처리되는지) 확인 후, 제어 소켓 쓰기를 메인 스레드에서만 하도록 할 것. 스트림 스레드가 쓰는 카운터를 읽을 때 동기화 필요 여부 확인
- 방향: 기본(클라이언트→서버)에서는 서버가 수신 측이라 보고가 필요. `-R`이면 클라이언트가 수신 측이라 보고 불필요. **`-R`은 허용, `--bidir`는 오류(IESEARCHBIDIR)로 막음** (12/01 결정, 7장 참고). `--bidir`는 양방향 판정 규칙을 정하면 풀 수 있음
- 하위 호환: 서버가 이 기능을 모르면(구버전) 보고가 안 옴 → 클라이언트는 보고 없음에 대비

완료 기준:
- `./src/iperf3 -c 127.0.0.1 -u -b 30M -t 5 --max-loss 1` 실행 시 클라이언트에 1초마다 예: `[report] lost 12 / 1908 (0.63%)`
- `tc ... rate 50mbit limit 50` 후 `-b 80M`이면 보고 손실률이 약 30%대
- 옵션 없이 실행하면 출력·동작 변화 없음, 기존 TCP 시험 정상

### 3단계. 클라이언트가 전송 중 목표 속도 변경
- 보고를 받으면 목표 속도를 바꾸는 함수 (처음엔 단순 규칙: 손실 > 기준이면 20% 하향, 아니면 20% 상향)
- **함정 3**: `iperf_check_throttle()`은 `start_time_fixed`부터의 **누적 평균**(`bytes_sent*8 / 경과 시간`)을 목표 속도와 비교한다. 시험 중 `settings->rate`만 바꾸면 하향 시 한동안 전송 정지, 상향 시 몰아서 전송(burst)이 생김 → 속도 변경 시점을 기준으로 다시 계산하도록 기준 시각·기준 바이트를 따로 두는 방식 필요
- **함정 4**: `settings->rate`는 스트림 스레드들이 계속 읽는다. 메인 스레드에서 바꿀 때 data race → atomic 또는 별도 동기화 설계
- 완료 기준: 1초 구간 출력의 Bitrate가 보고에 따라 실제로 오르내림, burst/정지 없음

### 4단계. 탐색 로직 (한 연결 안에서)
- 상한 = `--max-bitrate`. 이분 탐색: 통과 최고 속도와 실패 최저 속도 사이 중간으로 이동
- 잡음 처리: 경계 근처 2~3초 유지하며 재확인. 종료 조건: 두 값 차이가 불합격 속도의 5% 이하 (B단계와 같은 기준)
- 최종 출력: 시험한 속도별 결과(손실, 판정, 실패 이유)와 최종 속도. `-J` 출력에도 결과 포함
- 도움말의 TODO 3줄 추가:
```
  --max-loss #              UDP only: maximum acceptable packet loss (%).
                            Used as the pass criterion for rate search:
                            a rate passes if its loss is at or below #,
                            and fails if it is above.
```
- 완료 기준: `tc rate 50mbit limit 50`에서 결과가 약 50M 근처, 같은 조건 3회 결과가 비슷

### 5단계. RTT 기준 (`--max-rtt`) — 한 연결 안 탐색에 연결
- C단계에서 iperf3 안으로 옮긴 프로브를 그대로 사용 (구간별 RTT p95를 탐색 중에 읽도록)
- 손실 또는 RTT p95 중 하나라도 기준 초과 시 FAIL, 이유 표시 `(rtt)`/`(loss)`
- 참고 프로토타입: `qos-auto/probe.c` (master, 팀원 작성)
- 완료 기준: 큰 큐(`tc rate 50mbit`, limit 기본)에서 손실 0%여도 RTT 기준으로 50M 근처에서 멈춤

### 6단계. 검증·정리
- 조건별 결과 표: 병목 20/50/100 Mbit × 큐 크게/작게
- `qos-auto`(바깥 반복 실행)와 소요 시간·결과 비교 → 발표 근거
- Doxygen 주석, PR 작성(한국어), 리뷰 요청

---

## 7. 결정 사항

### 확정 (2026-12-01 ~ 12-14)
- 상한은 새 옵션 `--max-bitrate` (`-b` 재사용 안 함)
- `--search` + `-b` → 오류, `--search` + `-R` → 허용, `--search` + `--bidir` → 오류 (12/01)
- 탐색 판정에 수신률 검사 추가, 경계 보강은 이분 탐색 반복 (12/12, 회의안 변경)
- 이분 탐색 종료 기준: 상한의 5% → 불합격 속도의 5% (12/13). 상한을 넉넉히 줘도 한계를 찾음
- 수신률 검사 여유: 5% → 2% (12/13). 5%는 큰 큐의 3% 과부하를 합격시킴. 병목 아래 속도는 지연이 거의 늘지 않아(한계의 99%까지 약 1 ms) 지연 기준의 역할은 큰 큐가 숨기는 약한 과부하 판정
- 속도 탐색은 `--search` 하나로 통일, 상한 비율 후보(25·50·75·100%) 유지 (12/13, 팀 합의). qos scan(1M부터 두 배씩)은 쓰지 않음: `--search`는 iperf3 내부 구현이고, 후보 1개가 약 18초(5초×3회)라 후보 수가 적은 비율 방식이 빠름
- 탐색용 기본 시험 시간 5초: `--search`에서 `-t`·`-n`·`-k`가 없으면 시험 1회 5초 (`SEARCH_DURATION`, 12/13에 2초에서 변경). 1초는 큐 흡수로 오판정. 2초는 실제 네트워크에서 받는 쪽 측정 구간이 약 0.08초 길어 손실 0%여도 수신률이 4% 낮게 나오고(검사 여유 1%), 2초 탐색이 고른 속도가 10초 시험에서 불합격. 5초는 수신/송신 0.998, 고른 속도가 10초에서도 합격. 대가는 탐색 시간 약 2.5배
- 탐색은 `--search`로 명시적으로 켬 (`--max-loss`만으로 자동 탐색하지 않음)
- 작업 순서: 반복 측정 탐색(B) 먼저 → 지연 기준(C) → 한 연결 안 탐색(개선 단계)
- UDP 1번 기능 먼저, TCP 확장은 이후
- 지연 기준은 프로브 RTT 방식, 옵션 `--max-rtt` (12/14). 12/12의 `--max-delay`(UDP 보낸 시각으로 큐 지연) 제안은 철회: 이후 `--profile gaming`·`--profile meeting`(사용 목적별 요구사항과 차이 출력)은 "핑 50 ms 이하" 같은 절대 RTT가 필요한데, 큐 지연 방식은 부하로 늘어난 지연만 앎. 프로브는 (부하 중 − 무부하)로 늘어난 지연도 구할 수 있어 하나로 둘 다 처리
- 프로브는 `qos` 바깥 프로그램이 아니라 iperf3 안으로 이식 (12/14). 프로브 이식도 이준상 담당으로 변경(12/14, 팀원 동의). 역할은 C단계 참고
- `--max-rtt`는 `--search` 필수, `--search` 안에서 `--max-rtt`는 생략 가능 (12/14). `--profile`도 `--search` 필수 (12/14, 구현됨)
- 프로브 접점(필드 3개 + getter), 포트(서버 포트 + 1), 응답 0이면 오류 `IERTTPROBE` (12/14, 이준상). 상세는 C단계
- `--profile` (12/14, 이준상): graphtest의 프리셋을 master로 이식. 직접 준 `--max-loss`·`--max-rtt`·`--max-bitrate`가 프리셋보다 우선, 프리셋 RTT는 내장 프로브, 1200바이트는 `--profile`일 때만. 상세는 E단계
- graphtest 그래프 (12/14, 이준상): 결과 막대 표는 `--search` 끝에 자동, 실시간 화면은 `--live`일 때만, `QOS_EVENTS`·바깥 뷰어는 안 옮김. 측정 영향은 A/B로 확인 후 적용. 상세는 F단계
- `gaming`·`streaming` 손실 기준 (12/14, 이준상): 지금은 없음(`loss_pct` -1) → 루프백 `tc netem loss 5%`에서 streaming이 SUITABLE (12/14 2회 확인), gaming은 프로브 응답률 95% 기준에 걸려 우연히 HOLD.
  발표(12/15)에서는 한계로 밝히고 코드는 바꾸지 않음. 이후 두 프리셋 모두 **1%**로 넣음: ITU-T G.1010 Table I.1 영상 서비스(Videophone, One-way video) 손실 1% 미만.
  구현 시 `search_profiles[]`의 `loss_pct`, 도움말, `t_api`의 프리셋 `max_loss` 기대값 수정, `tc netem loss 5%` → FAIL `(loss)` 확인

### 미정 (팀 결정 후 진행, 정해지면 이 파일을 PR로 갱신)
- `--profile` 후속 (팀 결정): `rtt_idle_p95`(부하 전 RTT) 측정해 보고서에 넣을지, 프리셋 추가 여부
- 개선 단계의 상태 값 번호와 메시지 payload 형식

### TCP 확장 아이디어 (1번 완료 후)
- TCP 큐 지연 표시: 현재 RTT − 최소 RTT를 1초 출력에 표시. iperf3는 `tcpi_rtt`, `tcpi_rttvar`, cwnd, snd_wnd, 재전송은 읽지만 커널의 `tcpi_min_rtt`는 안 읽음 (EC2 `/usr/include/linux/tcp.h`에서 필드 존재 확인 필요)
- 지연 기준 TCP 최대 속도 탐색: B/개선 단계의 탐색 로직 재사용, 기준을 큐 지연으로
- TCP 속도 저하 원인 판정: `tcpi_busy_time`, `tcpi_rwnd_limited`, `tcpi_sndbuf_limited`로 수신 창/송신 버퍼/네트워크 제한 구분 (리눅스 전용, `#if` 필요)

## 8. 하지 말 것
- master에 직접 push, esnet/iperf로 PR
- 바깥 셸 스크립트로 기능을 대체 (교수님 지적 대상). 반복 측정(B)도 반드시 iperf3 내부 코드로 구현
- 옵션 미사용 시 기존 출력/동작 변경
- 디버그 출력이 남은 채 커밋
- 검증 없이 "동작한다"고 보고. 반드시 빌드 + 위 완료 기준 명령으로 확인 후 보고
- `CLAUDE.local.md`를 커밋
