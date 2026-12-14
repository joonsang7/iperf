# 두 맥북으로 UDP 손실과 부하별 응답 지연 측정하기

송신률 탐색은 **iperf3의 `--search`** 한 곳에서 실행합니다. `qos plan`은 저장된 탐색 결과를 읽어 RTT 측정 계획을 만듭니다. 이 단계에서는 트래픽을 보내지 않습니다.

[실시간 터미널 사용법](../TERMINAL.md)에서 두 맥북의 실행 예시를 볼 수 있습니다. 네트워크 없이 화면을 확인하려면 프로젝트 최상위 폴더에서 `bash terminal.sh --snapshot`을 실행하세요.

## 1. 이전 버전에서 바뀐 점

- 기존 `qos scan`의 옵션 방식과 위치 인자 방식은 모두 제거했습니다. 속도 상한을 생략하던 방식도 종료했습니다. 예전 `--loss 1 --cap 30`에 대응하는 본체 옵션은 `--search --max-loss 1 --max-bitrate 30M`입니다. **M 단위**를 붙여 주세요.
- 이전에 저장한 `iperf-qos-plan-v1`과 `iperf-qos-profile-v1` 형식은 그대로입니다. libiperf 버전과 측정 조건이 같으면 기존 계획으로 바로 `profile`을 실행하거나 기존 결과를 `compare`, `plot`에 사용할 수 있습니다. 새 탐색으로 만든 다른 계획과 섞어 비교할 수 없습니다.
- 새 계획을 만들 때는 업데이트한 클라이언트의 `iperf3 --search -J`가 필요합니다. 과거 탐색 JSON에는 양쪽 IP와 방향 등이 없어 계획으로 변환할 수 없습니다. 일반 `iperf3 -J` 결과도 사용할 수 없습니다.
- `--search`는 역방향과 병렬 스트림을 지원합니다. QoS 계획은 IPv4 정방향, 스트림 1개, 서버 포트 5201만 지원합니다. 다른 설정은 거절합니다.
- 자동 탐색과 QoS 부하는 UDP 페이로드를 1,200바이트로 고정합니다. UDP와 IP 헤더는 크기에서 제외합니다. `-l`을 생략하거나 `-l 1200`을 쓰면 됩니다. 다른 크기로 저장한 탐색 결과는 `qos plan`에서 거절하므로 새로 탐색하세요. 일반 UDP 단일 시험은 기본값이 1,200바이트이고 `-l`로 변경할 수 있습니다.

## 2. 빌드

양쪽 맥북에서 같은 통합 코드를 준비하고 `configure`, `src/`, `qos-auto/`가 있는 프로젝트 최상위 폴더에서 실행합니다. 아래는 OpenSSL 인증을 사용하지 않는 실습용 정적 빌드입니다.

```sh
./configure --disable-shared --enable-static --without-openssl
make -j4
make -C qos-auto CC=clang
./qos-auto/qos plan --help
```

이미 같은 설정으로 빌드했다면 `make -j4`부터 실행합니다. `make check`로 본체를, `make -C qos-auto check`로 계획 변환과 비교 및 그래프 출력을 검사합니다. 후자는 Python 3을 사용하며 네트워크 연결이 필요 없습니다.

## 3. 서버 맥북에서 터미널 두 개 열기

예시는 서버 IPv4가 `192.168.0.12`, 클라이언트 IPv4가 `192.168.0.3`인 경우입니다. 실제 Wi-Fi 주소를 사용하세요. 각 터미널을 프로젝트 최상위 폴더에서 실행합니다.

터미널 ①에서 iperf3 서버를 켭니다. TCP 제어와 UDP 부하에 5201을 사용합니다.

```sh
./src/iperf3 -s -B 192.168.0.12
```

터미널 ②에서 RTT 응답기를 켭니다. 첫 번째 IP는 서버, 두 번째는 응답을 허용할 클라이언트입니다. UDP 5202를 사용하며 `profile` 측정 중 필요합니다.

```sh
./qos-auto/qos echo 192.168.0.12 192.168.0.3
```

## 4. 클라이언트에서 탐색 후 동일한 계획으로 두 번 측정

아래 명령은 같은 터미널에서 차례로 실행합니다. 실험마다 새 폴더를 만들어 기존 결과를 보존합니다.

```sh
mkdir -p results
RUN=$(mktemp -d results/run.XXXXXXXX)
./src/iperf3 -c 192.168.0.12 -u --search --max-loss 1 --max-bitrate 30M -t 5 -J > "$RUN/search.json" &&
./qos-auto/qos plan "$RUN/search.json" --rtt-p95 40 --out "$RUN/plan.json"
```

`--max-loss 1`은 수신 손실률 1%를 뜻합니다. `--rtt-p95 40`은 `profile`과 `compare`의 40ms 판정 기준입니다. 탐색에는 RTT를 사용하지 않습니다. `qos plan`에서 `--out`을 생략하면 `results/plan.json`을 사용하며 기존 파일은 덮어쓰지 않습니다.

`Saved plan`을 확인한 뒤 공유기 설정을 변경하기 전에 첫 번째 측정을 실행합니다.

```sh
./qos-auto/qos profile "$RUN/plan.json" "$RUN/before.json"
```

공유기 설정 한 가지를 변경하고 두 맥북의 IP, 위치와 측정 방향이 유지되는지 확인합니다. 설정을 변경하지 않으면 반복 측정 간 차이를 볼 수 있습니다.

```sh
./qos-auto/qos profile "$RUN/plan.json" "$RUN/after.json"
./qos-auto/qos compare "$RUN/before.json" "$RUN/after.json"
```

## 5. 기능별 판정 규칙

### ① 손실률 기반 속도 탐색

`src/iperf_search.c`에서 상한의 25%, 50%, 75%, 100%를 시험하고 필요하면 합격 경계를 이분 탐색합니다. 합격하려면 3회 모두 실제 송신률과 수신률, 손실률 기준을 만족해야 합니다. Linux에서는 측정 가능한 경우 CPU steal도 검사합니다. 합격 후보 중 수신 처리량 중앙값이 가장 큰 후보를 선택합니다.

`qos plan`은 선택된 목표 송신률(`selected_target_bits_per_second`)과 허용 손실률(`max_loss`)을 가져옵니다. 선택값이 null이면 계획을 만들지 않습니다. `max_bitrate_reached`가 true라면 상한까지 통과한 것이므로 실제 한계는 더 높을 수 있습니다.

### ② 부하별 RTT와 응답 누락률

선택된 **목표 송신률**이 20 Mbps라면 단계는 0, 5, 10, 15, 20 Mbps입니다. 0%는 작은 요청만 보내는 무부하 기준입니다. 유부하 단계에서는 iperf 시험 시작 콜백이 별도 스레드를 시작합니다. 750 ms 후부터 75 ms마다 12바이트 UDP 요청을 보내고 클라이언트의 단조 시계로 RTT를 잽니다. 응답 기한은 500 ms입니다.

각 단계에서 40개씩 3회, 총 120개를 시도합니다. 기한 내 응답한 표본을 모아 정렬하고 `ceil(응답 개수 × 0.95)`번째 RTT를 출력합니다. 120개 모두 응답했다면 114번째 값입니다. 늦었거나 누락된 응답은 별도로 집계합니다. 기한 내 응답이 95% 미만(120개 중 114개 미만)이면 그 단계는 `INCONCLUSIVE`이며, 지연 차이 계산과 그래프에서 제외합니다.

### ③ 전후 비교

같은 계획인지 먼저 검사하고, 실제 송신률이 양쪽 모두 목표의 ±5% 안인지, 대응 회차의 전후 실제 송신률 차이도 목표의 5% 이내인지 검사합니다. 비교 가능한 단계에서 수신 손실률 최댓값(3회)과 단계 RTT p95가 모두 허용치 이하면 합격입니다. 무부하는 RTT 기준선으로 사용하며 최고 합격 송신률 계산에서는 제외합니다.

| 출력 | 읽는 법 |
| --- | --- |
| Selected target / median received | 선택한 목표 송신률 / 해당 후보의 수신 처리량 중앙값 |
| RTT p95 / probe missing | 기한 내 응답의 지연 p95 / 누락·시간 초과 비율 |
| RTT p95 change (after - before) | 같은 부하의 전후 지연 차이. 음수면 지연 감소 |
| Highest joint PASS change | 비교 가능 단계 중 손실·지연 기준을 함께 통과한 최고 목표 송신률의 변화. 양수면 상승 |
| INCONCLUSIVE / Excluded | 실제 부하 또는 RTT 자료가 판정 조건을 충족하지 못한 단계 |

예를 들어 변경 전후 10 Mbps에서 p95가 45 → 25 ms라면 차이는 −20 ms입니다. 최고 단계가 전후 모두 통과하면 더 높은 속도에서의 개선은 이 계획으로 측정되지 않습니다.

`compare` 출력 마지막의 터미널 그래프는 목표 송신률(Mbps)별 RTT p95(ms)를 표시합니다. `B`는 변경 전, `A`는 변경 후, `*`는 같은 칸에 표시된 두 값, `-`는 RTT 허용 기준입니다. 허용 기준이 표시 범위를 벗어나면 숫자로 안내합니다. 비교에서 제외된 단계는 그래프에서 비워 둡니다.

같은 측정 결과로 브라우저에서 열 수 있는 SVG를 만들려면 `plot`을 실행합니다. `plot`은 `compare`와 같은 계획 검사와 비교 기준을 사용합니다.

```sh
./qos-auto/qos plot "$RUN/before.json" "$RUN/after.json" --out "$RUN/rtt-p95.svg"
open "$RUN/rtt-p95.svg"
```

사용법은 `./qos-auto/qos plot --help`에서 확인할 수 있습니다. 비교 가능한 단계가 하나도 없으면 `compare`는 이유를 출력하고, `plot`은 오류를 표시하며 SVG를 생성하지 않습니다.

## 문제 해결

| 증상 | 확인할 것 |
| --- | --- |
| `missing connection addresses` | 새로 빌드한 iperf3로 다시 탐색합니다. 측정 중 두 맥북의 IPv4가 유지되는지 확인합니다. |
| `no passing candidate` | `search.json`의 `candidates`에서 FAIL과 HOLD의 이유를 확인합니다. 낮은 속도 구간이 필요하면 탐색 상한을 낮춰 다시 시험합니다. |
| `profile`에서 응답이 없음 | 서버의 UDP 응답기와 허용한 클라이언트 IP를 확인합니다. |
| `output already exists` | 새 출력 파일명을 사용합니다. 전후 측정의 입력 계획은 동일해야 합니다. |
| `plans differ` | 첫 측정과 같은 계획으로 두 번째 측정을 실행합니다. |
