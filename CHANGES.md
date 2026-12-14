# graphtest 변경 내역

기준 커밋은 `db0b432`이다. UDP 자동 탐색에 목적별 평가와 터미널 보고서를 추가했다. 프로그램은 선택한 iperf3 서버까지의 경로를 측정하고 설정을 제안한다. 공유기나 서비스 설정을 직접 변경하지 않는다.

## 목적별 자동 탐색

`-u --search --profile`에 다음 세 가지 프리셋을 추가했다. 방향별 탐색 상한은 기본 100 Mbps이며 `--max-bitrate`로 변경할 수 있다.

| 프리셋 | 측정 방향 | 판정 기준 |
|---|---|---|
| `gaming` | 다운로드 | GeForce NOW 1080p60 기준 25 Mbps 이상, RTT p95 80 ms 미만 |
| `streaming` | 업로드 | YouTube Live H.264 1080p60 권장 영상 비트레이트 17 Mbps 이상 |
| `meeting` | 양방향 동시 | Zoom 1080p 기준 업로드 3.8 Mbps 이상, 다운로드 3 Mbps 이상, RTT p95 150 ms 이하, 지터 40 ms 이하, 손실률 2% 이하 |

- 방향은 자동으로 정한다. 프리셋과 `-R`, `--bidir`를 함께 쓰면 오류를 표시한다.
- `--max-loss`는 meeting의 기본 손실 한도를 대체하며 나머지 두 프리셋에는 손실 한도를 추가한다.
- gaming과 meeting은 IPv4 UDP 5202의 Echo 응답으로 부하 중 RTT를 측정한다. 회차마다 40개 중 38개 이상 응답해야 한다. RTT p95와 응답 수는 프로젝트의 판정 방식이다.
- 후보별 세 회차를 모두 통과한 경우에만 추천 대상이 된다. 통과 후보 중 수신 처리량 중앙값이 가장 높은 후보를 선택한다. meeting은 업로드 중앙값으로 순위를 정하고 다운로드도 별도로 검사한다.
- 탐색과 QoS 부하 측정에서 UDP 페이로드를 1,200바이트로 고정했다. 일반 UDP 시험은 같은 기본값을 쓰며 `-l`로 변경할 수 있다.

## 터미널과 분석 결과

- 약 0.2초 간격으로 전송률 그래프를 갱신한다. 기본 탐색과 정밀 탐색 진행 상황, 현재 최선 후보, 회차별 측정값, 실패와 보류 사유를 표시한다.
- 프리셋 보고서에는 시험 서버와 목표 화질, 측정값과 기준값, 종합 판정, 권장 설정 및 재측정 방법을 표시한다.
- 통과 후보가 있으면 SUITABLE, 기준을 충족하지 못하면 UNSUITABLE, 측정 보류나 상한 부족으로 판단하기 어려우면 INCONCLUSIVE를 표시한다. 로컬 루프백 시험은 인터넷 품질을 검증하지 않는다.
- 시험 부하와 앱 설정값은 다르다. 예를 들어 100 Mbps에서 streaming이 통과해도 영상 인코더 권장값은 17,000 Kbps다. 오디오와 전송 오버헤드에 필요한 여유를 별도로 확인한다.
- `-J`로 프리셋 결과를 저장하면 `search.recommendations`에 분석 근거와 권장 조치가 포함된다. 기존 프리셋 없는 탐색도 유지했다.

## 실행 예시

프로젝트 루트에서 본체와 QoS 도구를 빌드한 뒤 각 서버를 별도 터미널에서 실행한다.

```bash
make -j4
make -C qos-auto CC=clang
```

```bash
./src/iperf3 -s -B 127.0.0.1
```

```bash
# gaming과 meeting에 필요
./qos-auto/qos echo 127.0.0.1 127.0.0.1
```

클라이언트에서는 목적에 맞는 명령 한 줄을 실행한다.

```bash
./src/iperf3 -c 127.0.0.1 -u --search --profile gaming
./src/iperf3 -c 127.0.0.1 -u --search --profile streaming
./src/iperf3 -c 127.0.0.1 -u --search --profile meeting
```

두 기기에서의 실행 방법과 기준 출처는 [터미널 사용 설명서](TERMINAL.md)에 정리했다.

## 구조 및 호환성

- 중복 탐색 명령 `qos scan`과 초기 실험 코드 `qos/once.c`, `qos/scan.c`를 제거했다. 기존 사용자는 [QoS 안내](qos-auto/README.md)에 따라 본체의 `--search -J` 결과로 `qos plan`을 생성한다. 이 변환에는 단일 스트림 업로드 시험과 명시적인 손실 한도가 필요하다.
- 웹 대시보드는 제외했다. `terminal.sh`의 Before/After 측정, 터미널 재생과 SVG 출력은 유지했다.
- `verified/terminal.jsonl`은 재생 테스트용 루프백 기록이다. 개인 실험 결과와 빌드 로그는 커밋에서 제외했다.

## 검증과 병합 참고 사항

- `make check` 5개와 `make -C qos-auto check CC=clang` 6개를 통과했다. `bash terminal.sh --snapshot`으로 저장 기록의 화면 출력도 확인했다.
- 세 프리셋은 로컬 루프백에서 실행했다. 보고서의 성공, 실패, 보류 화면은 모의 데이터로 검증했다. 실제 서비스 경로나 두 기기 사이의 Wi-Fi 성능은 별도 검증이 필요하다.
- `origin/master`의 `ccca64f`와 비교했을 때 `src/iperf_search.c`의 이분 탐색 구간에서 충돌이 예상된다. 병합 시 master의 경계 속도 기반 종료 조건과 수신률 허용 오차 2%를 프리셋의 최소 처리량 처리 및 양방향 검사와 함께 검토해야 한다.
