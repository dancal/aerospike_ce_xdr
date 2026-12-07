# Aerospike CE XDR (aerospike-ce-xdr)

Aerospike Community Edition(8.1.2.5 기반)에 **양방향(active-active) XDR**을 붙인 구현이다.
서버에는 최소 패치만 넣고, 실제 전송은 노드별 사이드카 데몬 **`aerospike-ce-xdr`(C++17)** 가 맡는다.
동기화와 충돌 해결은 **bin 단위 LWW(last-writer-wins)** 로 한다.
**다중 노드 클러스터**(예: DC당 6대, 노드마다 데몬 1개)를 지원하고, **Prometheus 메트릭**(`:9146/metrics`)을 낸다.

```
            DC1                                             DC2
 ┌────────────────────────────┐                 ┌────────────────────────────┐
 │ server-dc1  (patched CE)   │                 │ server-dc2  (patched CE)   │
 │   src-id 1, ring, tombs    │                 │   src-id 2, ring, tombs    │
 │        ▲ loopback          │                 │        ▲ loopback          │
 │        │ type-5 + XDR write│                 │        │                   │
 │ daemon-dc1 aerospike-ce-xdr│◀── TCP :3100 ──▶│ daemon-dc2 aerospike-ce-xdr│
 └────────────────────────────┘ batch/ack/hb    └────────────────────────────┘
```

## 1. 디렉터리

| 경로 | 내용 |
|---|---|
| `temps/aerospike-server/` | CE 서버 소스(저장소에 포함하지 않음). `build_server.sh`가 처음 실행될 때 8.1.2.5 태그를 받아 로컬 브랜치 `ce-xdr`에 패치를 적용한다. |
| `patches/ce-xdr.patch` | 서버 패치 전체(base: 태그 `8.1.2.5`, "Publish CE v8.1.2.5 to master") |
| `daemon/` | 데몬 소스(`src/*.cc,h`, `Makefile`) — 외부 의존성 없음 |
| `docker/` | `builder`(서버 빌드), `aerospike`(서버 런타임), `daemon`, `tests`, `nettools` Dockerfile |
| `config/dc{1,2}/` | 단일 노드 베드의 `aerospike.conf`, `aerospike-ce-xdr.conf` |
| `config/cluster/dc{1,2}/` | 클러스터 베드(DC당 3노드, RF 2) 설정 — DC 안의 모든 노드가 같은 파일을 쓴다 |
| `docker-compose.yml` | 2 DC × (서버 + 사이드카) 테스트 베드, 프로젝트명 `aerospike-ce-xdr` |
| `docker-compose.cluster.yml` | 2 DC × 3노드 클러스터 베드, 프로젝트명 `aerospike-ce-xdr-cluster` (+ `monitoring` 프로파일: Prometheus) |
| `monitoring/` | Prometheus 설정 예시, 알림 규칙(`alerts.yml`), Grafana 대시보드(`grafana-dashboard.json`) |
| `tests/` | pytest 통합 테스트(단일 노드 33개 + 클러스터 전용 8개, 실제 75초 네트워크 단절 포함), `netfault.py`(장애 주입) |
| `run_performance.sh`, `tools/perf.py`, `tools/long_outage.py` | 성능/복원력 벤치마크, 장시간 단절 테스트 — 결과는 `perf_results/`(저장소에 포함하지 않음) |
| `docker/nettools.Dockerfile` | 장애 주입용 iptables/tc 이미지(`aerospike-ce-xdr-nettools`) |
| `tools/xdr_meta.py` | 레코드의 bin별 LUT/src/tombstone 메타 덤프(디버깅) |
| `tools/bench.py` | 간이 처리량/지연 측정 |
| `reports/` | EE XDR 조사 보고서와 설계 결정(C9) |
| `VERSION`, `packaging/server.commit` | 고정한 CE 서버 버전(= 릴리스 버전)과 그 upstream 커밋 |
| `packaging/`, `.github/workflows/release.yml` | deb/rpm 패키지 빌드, 설치 smoke test, GitHub Release 자동화(8장) — 결과는 `dist/`(저장소에 포함하지 않음) |

## 2. 빌드·실행·테스트

```bash
# 1) 서버 빌드 → aerospike-ce-xdr-server:latest   (로그: logs/build.log)
#    최초 실행 시 CE 8.1.2.5 소스 clone + patches/ce-xdr.patch 적용 + builder 이미지 빌드
./build_server.sh

# 2) 데몬/테스트 이미지 빌드 + 기동 (호스트 포트는 하나도 열지 않음)
docker compose build
docker compose up -d

# 3) 통합 테스트 (aerospike-ce-xdr-net 안에서 실행, 장애 테스트를 위해 docker.sock 마운트)
docker build -t aerospike-ce-xdr-nettools:latest -f docker/nettools.Dockerfile docker   # 최초 1회
docker compose --profile test run --rm tests                         # 전체(~2분)
docker compose --profile test run --rm tests pytest -m "not slow"    # 단절 테스트 제외(~30초)

# 3-1) 클러스터 베드(DC당 3노드, RF 2) + Prometheus — 3.5절, 7장
docker compose -f docker-compose.cluster.yml --profile monitoring up -d --wait
docker compose -f docker-compose.cluster.yml --profile test run --rm tests   # 클러스터 전용 포함(~3분)

# 4) 성능 테스트 (5장)
./run_performance.sh            # 표준 (~8분)
./run_performance.sh --quick    # 짧게 (~3분)
./run_performance.sh --full     # 60초 부하 + 링 overflow 단절 시나리오 (~9분)
./run_performance.sh --long-outage 4   # 장시간 단절 압축 테스트 (~5분, 5.1절)

# 상태 조회 / 일시정지(링크 단절 모사)
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --stats server-dc1:3100
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --pause server-dc1:3100 on|off

# 레코드 메타 확인 (해당 노드의 네트워크 네임스페이스에서 실행해야 함 — loopback 전용)
docker run --rm --network container:aerospike-ce-xdr-server-dc1 -v $PWD/tools:/t aerospike-ce-xdr-tests:latest \
    python /t/xdr_meta.py test <set> <key>

docker compose down            # 정리 (memory 엔진이라 데이터도 사라짐)
```

호스트를 다른 서비스와 같이 쓰므로 컨테이너, 네트워크, 이미지 이름은 모두 `aerospike-ce-xdr` 접두사를 쓰고 호스트 포트는 열지 않는다.

| 구분 | 이름 |
|---|---|
| compose 프로젝트 / 네트워크 | `aerospike-ce-xdr` / `aerospike-ce-xdr-net` |
| 서버 컨테이너 (서비스·DNS) | `aerospike-ce-xdr-server-dc1/2` (`server-dc1/2`) |
| 데몬 컨테이너 (서비스) | `aerospike-ce-xdr-daemon-dc1/2` (`daemon-dc1/2`) |
| 데몬 바이너리 / 설정 | `/usr/bin/aerospike-ce-xdr` / `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf` |
| 이미지 | `aerospike-ce-xdr-{server,daemon,tests,builder,nettools}:latest`, 패키지 빌더 `aerospike-ce-xdr-pkg-builder:<distro>` |
| 서버 내부 | 예약 set `_ce_xdr`(checkpoint, 클러스터 공유 메타), 환경 변수 `CE_XDR_RING_ENTRIES`·`CE_XDR_SCAN_MAX`, 예약 bin `__xdr_floor__` |
| 클러스터 베드 | 프로젝트·네트워크 `aerospike-ce-xdr-cluster(-net)`, 컨테이너 `aerospike-ce-xdr-cluster-{server,daemon}-dc{1,2}-n{1..3}`, `aerospike-ce-xdr-cluster-prometheus` |

## 3. 동작 원리

### 3.1 버전과 충돌 해결 규칙

- 전역 버전은 **(LUT, src-id)** 쌍이고, 사전식으로 비교한다. generation은 각 DC 안에서만 쓴다.
- XDR 네임스페이스의 LUT는 **HLC**다. 갱신 규칙은 `lut = max(now, 이전 lut + 1)`이다.
- **bin마다 LUT와 src-id**를 저장한다. `lut==0`은 "레코드 LUT와 같음", `src==0`은 "로컬 출처"라는 뜻이다.
- 원격에서 들어온 bin은 **stamp가 더 클 때만** 반영한다. 같거나 작으면 이미 반영된 것으로 보고 버린다. 모든 bin이 지면 `LOST_CONFLICT`를 반환한다.
- 레코드 삭제는 예약 bin `__xdr_floor__`에 **delete floor** stamp를 남기는 방식이다. floor보다 **엄격히 오래된** bin은 tombstone이 된다. 결과는 다음과 같다.
  - 삭제보다 늦은 쓰기는 살아남는다.
  - 삭제보다 이른 쓰기는 늦게 도착해도 레코드를 되살리지 못한다(부활 방지).
- 모든 bin이 tombstone이면 **bin cemetery**가 된다. 인덱스에는 남지만 클라이언트에는 보이지 않는다.
- replace는 "전체 tombstone + 새 bin"으로 처리한다. 새 bin은 floor와 stamp가 같아서 살아남는다.
- void-time(TTL)은 **레코드 LUT 기준 LWW**다. 쓰기, touch, TTL 변경 중 마지막 것의 TTL이 이긴다. TTL 단축(무기한 → 300초 등)도 전파된다. 레코드 LUT가 같을 때만 max-merge(0 = 무기한 우선)로 결정한다.
- 한쪽에서 만료된 레코드는 다른 쪽의 더 늦은 쓰기가 오면 **전체 bin과 함께** 되살아난다. 그래서 기본값으로 레코드의 전체 상태(모든 bin)를 보낸다(`ship-local-bins-only`).

### 3.2 서버 패치 (`patches/ce-xdr.patch`, 15개 파일)

- **`base/xdr_ext.{h,c}`(신규)**
  - namespace별 **변경 링**: 엔트리 1M개, (digest, lut).
  - **type-5 제어 프로토콜**(loopback만 허용): PULL / READ_META / SCAN / SET_SAFE_LUT / STATUS / CLUSTER.
    - CLUSTER: 클러스터 키, 자기 node-id, succession 목록, **이 노드가 (acting) master인 파티션 비트맵**.
    - SCAN: master 파티션만 보는 옵션, 파티션당 응답 상한(`CE_XDR_SCAN_MAX`, 기본 20만)을 넘으면 마지막 digest부터 **이어서 스캔**(resume).
  - **tomb raider**: safe-LUT보다 오래된 cemetery를 제거한다.
  - floor/tombstone 헬퍼.
- **`rw_utils_ce.c`**: bin 단위 resolve, stamp 적용, 삭제를 쓰기로 변환, HLC 경계, void-time merge, skew 상한(60s)이 바뀌었다. 실패 시 unwind 범위도 넓혔다.
- **`bin_ce.c`, `record_ce.c`, `flat_ce.c`**: bin tombstone 상태, cemetery 통계와 set-index 처리, src-id와 cemetery 플래그를 저장하는 부분이 바뀌었다.
- **`record.c`**: **replica 쓰기는 변경 링에 넣지 않는다.** 레코드는 그 쓰기를 실행한 master의 데몬만 보낸다(3.5절).
- **XDR 적용 시 레코드 LUT는 원본의 LUT를 유지**한다(도착 시각이 아니라). 그래야 다음에 도착하는 상태와 TTL LWW 비교가 전송 지연과 무관하게 맞다.
- **`write.c`, `read_touch.c`, `udf_record.c`**: 공용 코드를 최소한으로 고쳤다.
  - replace 시 기존 bin을 읽는다.
  - read-touch와 UDF에서 bin LUT를 고정한다.
- **`delete_ce.c`**: XDR ns에서 batch/내부 삭제를 거부한다.
- **`cfg.c`, `cfg_info.c`**: `xdr { src-id }`, `conflict-resolve-writes`, `xdr-tomb-raider-period` 등의 사용을 허용한다.
- **`xdr_ce.c`**: 훅을 xdr_ext에 연결한다.
  - XDR로 들어온 쓰기는 링에 넣지 않는다(루프 방지).
  - 서버 설정의 `dc` 컨텍스트는 거부한다. DC는 aerospike-ce-xdr에서 설정한다.

### 3.3 aerospike-ce-xdr

| 구성요소 | 역할 |
|---|---|
| shipper (peer당 1) | PULL(이 노드가 master로 실행한 변경) → digest 중복 제거 → READ_META → 레코드의 **모든 bin**(stamp 포함)과 void-time, 레코드 LUT를 BATCH로 보낸다. 수신 측은 stamp로 걸러내므로 이미 가진 bin은 무시된다. 최대 `max-inflight-batches`개를 ack 없이 **파이프라이닝**해 WAN RTT를 숨긴다. peer 주소 목록 중 하나(node-id로 분산)에 붙고, 실패하면 다음 주소로 넘어간다. heartbeat로 자기 LST와 **클러스터 LST**를 알린다. 넘겨받은 파티션은 handoff 복구(3.5절)로 보낸다. |
| receiver | HELLO, BATCH, HEARTBEAT, STATS, PAUSE를 처리한다. 배치는 데몬 공용 **apply pool**(`apply-threads`개 워커, 각자 로컬 연결)에서 **여러 배치를 동시에** 적용한다. LWW라 순서와 무관하다. ack는 연결별 acker 스레드가 순서대로 보낸다. 레코드마다 **XDR write**를 보낸다(INFO1_XDR, op별 8B stamp, tombstone은 NULL particle, field 251 void-time). 일시 오류는 재시도한다. |
| publisher | 1초마다 클러스터 뷰(파티션 소유권)를 갱신하고, 노드별 진행 상황을 `_ce_xdr` 공유 레코드에 기록한다. `safe = min(클러스터 LST, peer 클러스터가 알려준 LST)`를 계산해 SET_SAFE_LUT로 서버에 알린다. 클러스터 epoch 확인, 지연 알람과 주기 통계 로그도 맡는다. |
| metrics | `metrics-listen`(기본 `0.0.0.0:9146`)에서 Prometheus 텍스트 포맷으로 `/metrics`를 낸다(7장). |

- **LST**: 이 값보다 작은 stamp의 로컬 변경은 모두 peer에 반영됐다는 기준선이다.
  - 링을 다 비웠으면 `now − lst-margin-ms`로 올린다.
  - 다 비우지 못했으면 `min(now, batch 최대 lut) − margin`으로 올린다.
- **복구**(LST 이후 전체 SCAN 후 재전송). 다음 경우에 수행한다.
  - 데몬 시작 시(checkpoint에서 LST를 읽음)
  - 링 overflow(gap)
  - 로컬 서버 재시작(epoch 변경)
  - 전송 실패
  - **backlog 기반 scan catch-up**: 링 backlog가 `max(scan-catchup-min-backlog, ns 레코드 수)`를 넘을 때. 쓰기가 전송 능력을 넘거나 긴 단절 뒤라는 뜻이다. 링은 갱신마다 한 번씩 보내지만 SCAN은 바뀐 레코드당 한 번만 보내므로 항상 더 싸다.
- **링크 장애 감지**: blackhole이면 send/recv 타임아웃(`peer-timeout-ms`, 10초)과 TCP keepalive로 감지한다. 재연결은 `connect-timeout-ms`(3초)와 백오프 최대 `reconnect-max-backoff-ms`(1초)로 시도한다.
- **peer 클러스터 데이터 유실 감지**(HELLO_ACK/HB_ACK의 **클러스터 epoch** 변경): 클러스터 epoch은 `_ce_xdr`의 레코드에 있는 무작위 값이다. 클러스터 전체가 데이터를 잃어 그 레코드가 사라졌을 때만 새로 만들어진다. 노드 한 대가 재시작하면 replica가 레코드를 갖고 있으므로 바뀌지 않는다. 바뀌면 다음을 한다.
  - LST를 0으로 되돌린다.
  - **출처와 관계없이 모든 bin**을 다시 보낸다(`resync_all`, checkpoint에도 저장).
- 같은 bin에 대해 반영이 멱등이고 순서와 무관하므로, 같은 내용을 다시 보내도 언제나 안전하다.

### 3.4 설정

**서버(`aerospike.conf`)**

```
xdr { src-id 1 }                      # DC마다 1~255, 서로 달라야 함
namespace test {
    conflict-resolve-writes true      # 이 ns를 CE XDR 대상으로 지정
    xdr-tomb-raider-period 5          # 초 (기본 120)
    storage-engine memory { ... }     # v1은 memory 엔진 권장
}
```

변경 링 크기는 서버 환경 변수 `CE_XDR_RING_ENTRIES`로 정한다(기본 4,194,304개, 112MiB/ns, compose에 명시). 링을 넘는 지연은 SCAN으로 메운다.

다음 경우에는 서버가 기동을 거부한다.
- XDR ns가 있는데 `src-id`가 없는 경우
- XDR ns에 eviction(`evict-indexes-memory-pct`, `evict-used-pct`)이 설정된 경우

**데몬(`aerospike-ce-xdr.conf`)**

| 지시어 | 기본값 | 의미 |
|---|---|---|
| `dc-name`, `namespace` | 필수 | |
| `aerospike` | 127.0.0.1:3000 | 로컬 노드(loopback이어야 함) |
| `listen` | 0.0.0.0:3100 | peer 수신 주소 |
| `peer <name> <host:port>[,<host:port>...]` | ≥1 | 원격 DC의 aerospike-ce-xdr들 — **원격 클러스터의 모든 노드**를 적는다. 하나에 붙고 실패하면 다음으로 넘어간다. |
| `lst-margin-ms` | 2000 | 링에 아직 들어오지 않은 쓰기를 감안한 여유 |
| `pull-interval-ms` / `pull-max` | 20 / 20000 | |
| `batch-records` | 500 | READ_META와 BATCH 크기(≤2000) |
| `max-inflight-batches` | 16 | ack 없이 보낼 수 있는 배치 수(파이프라이닝) |
| `apply-threads` | 32 | 수신 쪽 apply pool 워커(로컬 연결) 수 |
| `scan-catchup-min-backlog` | 200000 | 링 backlog가 max(이 값, 레코드 수)를 넘으면 SCAN으로 따라잡는다(0이면 끔) |
| `heartbeat-ms` / `checkpoint-ms` / `safe-lut-period-ms` | 1000 | |
| `lag-alarm-ms` | 60000 | 초과하면 `ALARM` 로그(이 동안 tombstone 보존) |
| `scan-pids-per-request` | 64 | 복구 SCAN 단위 |
| `peer-timeout-ms` | 10000 | 연결된 링크의 send/recv 타임아웃(blackhole 감지) |
| `connect-timeout-ms` | 3000 | |
| `reconnect-max-backoff-ms` | 1000 | |
| `metrics-listen` | 0.0.0.0:9146 | Prometheus `/metrics` 주소(`off`면 끔). 공식 aerospike-prometheus-exporter의 기본 포트(9145)와 겹치지 않게 했다. |
| `handoff-grace-ms` | 30000 | master가 바뀌어 더는 보낼 수 없게 된 변경이 있으면, 새 master가 복구 지점을 잡을 때까지 이 시간 동안 자기 LST를 그 아래에 둔다 |
| `departed-safe-grace-ms` | 60000 | 클러스터를 떠난 노드의 LST를 safe-LUT 계산에 이 시간만큼 더 반영한다 |
| `departed-retain-ms` | 3600000 | 떠난 노드의 LST를 복구 시작점 계산에 반영하고 기록을 남겨 두는 시간. 지나면 기록을 지운다 |
| `ship-local-bins-only` | false | true면 로컬 출처 bin만 보낸다(대역폭 절약). 다만 원격 출처 bin만 있는 레코드에 대한 touch와, 한쪽에서 만료된 레코드의 복원이 불완전해진다. |
| `log-level` | info | debug / info / warning / error |

### 3.5 클러스터 운영 (예: DC당 6대)

**배치**: 모든 노드에 데몬을 하나씩 사이드카로 띄운다(loopback으로 자기 노드에 붙음). DC 안의 모든 노드는 같은 `aerospike.conf`(같은 `src-id`)와 같은 `aerospike-ce-xdr.conf`를 쓴다. `peer`에는 원격 DC의 모든 노드를 적는다.

```
# 6대 클러스터 DC1의 aerospike-ce-xdr.conf (6대 모두 동일)
dc-name    dc1
namespace  test
peer dc2 dc2-n1:3100,dc2-n2:3100,dc2-n3:3100,dc2-n4:3100,dc2-n5:3100,dc2-n6:3100
```

**동작**:

| 상황 | 처리 |
|---|---|
| 평상시 | 각 노드는 **자기가 master로 실행한 쓰기만** 변경 링에 기록하고, 자기 데몬이 보낸다. replica는 기록하지 않으므로 RF와 관계없이 **레코드당 한 번**만 전송된다. 6대면 데몬 6개가 나눠서 보낸다. |
| 수신 | 원격 데몬 6개가 각자 이 DC의 데몬 하나에 붙는다(node-id로 분산). 받은 쓰기는 로컬 노드에 적용하고, master가 아니면 서버가 master로 proxy한다. |
| 진행 공유 | 각 데몬은 `_ce_xdr`의 공유 레코드에 노드별 bin으로 자기 LST를 1초마다 기록한다. **클러스터 LST** = 모든 현재 노드 LST의 최솟값이다. 데몬이 없는 노드가 있으면 클러스터 LST를 모르는 것으로 보고 툼스톤 회수를 멈춘다(ALARM). |
| 노드 장애 | replica가 즉시 master가 된다. 새 master의 데몬은 **넘겨받은 파티션을 클러스터 LST(죽은 노드의 마지막 기록 포함)부터 스캔해** 보낸다(handoff 복구). 죽은 노드가 보내지 못한 변경은 replica에 있으므로 빠짐없이 전송된다. 스캔이 끝날 때까지 자기 LST를 그 지점에 묶어 둔다. |
| 마이그레이션(노드 추가 등) | 파티션을 얻은 노드가 같은 handoff 복구를 한다. 파티션을 잃은 노드는 이미 기록한 변경을 계속 보낸다. 레코드가 이미 사라져 못 보낸 것은 `handoff-grace-ms` 동안 LST를 그 아래에 둬서, 새 master의 복구 지점이 그것을 덮도록 한다. |
| 툼스톤 회수(safe-LUT) | `min(이 클러스터 LST, peer 클러스터가 heartbeat로 알려준 클러스터 LST)`. 모든 노드의 데몬이 그 지점까지 보냈고 원격의 모든 노드도 그 지점까지 보냈을 때만 툼스톤을 지운다. |
| 노드 재시작 | 클러스터 epoch이 그대로라 원격은 전량 재전송을 하지 않는다. 재시작한 노드의 데몬은 클러스터의 가장 낮은 지점부터 자기 master 파티션을 복구한다. |
| 클러스터 전체 데이터 유실 | 클러스터 epoch 레코드가 사라져 새 epoch이 생긴다. 원격 데몬들이 모두 전량 재전송한다(`resync_all`). |

**운영 권장사항**:
- 데몬은 **모든 노드에** 띄운다. 빠진 노드가 있으면 그 노드가 master인 변경이 전송되지 않는다. 툼스톤도 회수되지 않는다(`CeXdrNodeNotReporting` 알림).
- `src-id`는 DC 단위다. **같은 DC의 노드는 같은 값, DC끼리는 다른 값**을 쓴다.
- **RF ≥ 2**. RF 1이면 노드가 죽을 때 아직 보내지 않은 변경도 함께 사라진다.
- **`node-id`를 고정**한다(`service { node-id ... }`). node-id가 바뀌면 이전 ID의 기록이 `departed-retain-ms`(1시간) 동안 복구 시작점을 낮게 붙잡는다. 정합성 문제는 아니고 스캔이 그만큼 커진다.
- 데몬 사이 포트 3100은 원격 DC 노드들끼리 서로 열려 있어야 한다. 메트릭 포트 9146은 Prometheus에서만 열면 된다.

## 4. 테스트 결과

- 단일 노드 베드: `docker compose --profile test run --rm tests` 결과 **33 passed**(약 130초)다. 클러스터 전용 테스트는 건너뛴다.
- 클러스터 베드: `docker compose -f docker-compose.cluster.yml --profile test run --rm tests` 결과 **37 passed**다. 공통 테스트 29개와 클러스터 전용 8개를 3노드 RF 2에서 실행하고, 단일 노드 전용 3개는 건너뛴다.

| 파일 | 검증 내용 |
|---|---|
| `test_replication.py` | 양방향 전송, 전체 타입(int/str/유니코드/float/bytes/list/map/bool/GeoJSON), user key, bin 병합, bin 삭제, increment/CDT, **핑퐁 없음**, 예약 bin 거부, 2,000건 |
| `test_conflicts.py` | 단절 중 서로 다른 bin 동시 수정 → 둘 다 보존, 같은 bin → 최신 값, 양쪽 동시 생성, 삭제 전파, 삭제→더 늦은 갱신 보존, 갱신→더 늦은 삭제 승리, **오래된 쓰기로 인한 부활 없음**, 재생성, replace, replace와 동시 갱신, bin 삭제 경합, TTL과 touch 전파, 만료 |
| `test_convergence.py` | 양쪽 1,500건씩 무작위 put / bin 삭제 / remove / replace를 동시에 수행(단절 포함 시나리오 포함) → 두 DC 전체 덤프가 일치 |
| `test_ttl_outage.py` | 원격 출처 레코드에 대한 touch 전파, **한쪽에서 만료되는 동안 다른 쪽이 갱신 → 전체 bin 복원**, 양쪽 만료 → 계속 없음, **TTL 단축 전파**, 단절 중 bin 갱신 vs 더 늦은 touch → 더 늦은 TTL 승리 |
| `test_zz_faults.py` | safe-LUT 이후 tomb raider 회수(양쪽), **데몬 중지 중 500건 쓰기와 삭제 → checkpoint 기반 복구**, **DC2 서버 재시작(데이터 유실) → DC1이 DC2 출처 bin까지 포함해 전량 복원** |
| `test_zz_cluster.py` (클러스터) | 노드별 master 합계 4096, **RF 2에서도 레코드당 한 번만 전송**(모든 노드가 자기 몫을 보냄), **노드 하나가 멈추면 모든 노드의 safe-LUT가 그 노드의 진행 아래에 머묾**(툼스톤 보존) → 재개 후 진행, **master 노드가 아직 보내지 않은 변경을 가진 채 죽음 → replica들이 넘겨받아 전송(handoff 복구, 스캔 이어받기 포함)**, 원격 노드 재시작은 전량 재전송이 아님(클러스터 epoch 유지), 부하 중 노드 재시작 후 두 DC 일치, `/metrics` 형식과 값, **Prometheus 수집과 알림 규칙 평가** |
| `test_zz_partition.py` (slow) | **실제 75초 네트워크 단절**(iptables blackhole, 양방향): 단절 중 양쪽이 각각 약 3.3만 건의 쓰기, bin 삭제, 삭제, replace를 같은 키들에 수행한다. 감지 10초, ALARM(lag > 60초), 복구 후 **1초 안에 두 DC 완전 일치**, lag 정상화까지 확인한다. |

## 5. 성능 테스트 (`run_performance.sh`)

`run_performance.sh`가 테스트 베드를 띄우고(필요하면 `--rebuild`), 테스트 컨테이너에서 `tools/perf.py`를 실행한다.

- **결과 저장**:
  - `perf_results/<시각>/`: `summary.md`, `summary.json`, 시나리오별 `*_timeseries.csv`(1초 간격 데몬 지표), `daemon.log`
  - `perf_results/history.csv`: 실행마다 한 줄씩 누적
- **직전 실행 비교**: 같은 시나리오의 핵심 지표가 `--threshold`(기본 25%)보다 나빠지면 `REGRESSION`으로 표시하고 exit 3으로 끝난다. 수렴에 실패하면 exit 1이다.
- **반복 실행**: `--repeat N --interval S`(`--repeat 0`은 무한 반복). cron 예: `0 * * * * cd /home/docker_work/aerospike_xdr && ./run_performance.sh --quick >> perf_results/cron.log 2>&1`
- **지연 측정**: 원천 DC에서 20ms마다 **새 키**에 `time.time_ns()`를 쓰고, 대상 DC에서 1ms 간격으로 확인한다. 같은 호스트라 시계가 같다.
- **수렴 검사**: 모든 시나리오가 끝날 때 양쪽 레코드 수와 순서 무관 체크섬(digest + 전체 bin)이 일치해야 한다.
- **장애 주입**: 노드의 네트워크 네임스페이스 안에서만 적용한다. 데몬 사이 트래픽만 대상이며 클라이언트 트래픽은 건드리지 않는다.
  - 단절: iptables DROP
  - WAN 지연: tc netem, 상대 DC로 가는 트래픽만

시나리오(`--scenarios`):

| 시나리오 | 내용 |
|---|---|
| `steady` | 양쪽 DC가 각 `--steady-rate`(기본 2만/s)로 쓴다. 정상 운영 지연을 본다. |
| `oneway` / `bidir` | 최대 속도로 DC1만 / 양쪽 모두 쓴다(키 30만 개 공유). 과부하 시 동작을 본다. |
| `wan_steady` / `wan` | 위와 같은 부하에 WAN RTT(`--wan-rtt-ms`, 기본 50ms)를 건다. |
| `partition` | **실제 75초 blackhole** 동안 양쪽이 각 5천/s로 쓴 뒤 복구 → 재연결과 수렴 시간을 본다. |
| `partition_heavy` | 위와 같되 최대 속도로 쓴다. 링 4M을 넘으므로 SCAN catch-up 경로를 탄다. |

### 측정 결과 (2026-12-07, `--full`, 단일 호스트 128코어, DC당 노드 1대, memory 엔진, 100B 값)

| 시나리오 | 쓰기 | 복제 지연 p50 / p99 | 부하 종료 후 drain | 수렴 |
|---|---|---|---|---|
| steady (2만/s × 2 DC) | 4.0만/s | **2.4ms / 10ms** | 0.01s | ✅ |
| wan_steady (RTT 50ms) | 4.0만/s | **120ms / 354ms** | 0.18s | ✅ |
| oneway (최대) | 36.4만/s | 3.2s / 3.5s | 1.7s | ✅ |
| bidir (최대) | 66.0만/s | 3.1s / 3.6s | 2.5s | ✅ |
| wan (최대, RTT 50ms) | 16.0만/s | 10.0s / 12.2s | 1.6s | ✅ |

| 단절 시나리오 (실제 blackhole 75초) | 단절 중 쓰기 | 감지 | 재연결 | **복구 후 수렴** |
|---|---|---|---|---|
| partition (5천/s × 2 DC) | 75만 건 | 10.1s | 0.8s | **6.2s** ✅ |
| partition_heavy (최대) | **5,678만 건** | 10.6s | 0.8s | **6.8s** ✅ |

- 쓰기가 전송 능력을 넘는 과부하 구간(같은 키 30만 개에 초당 36만~66만 건 갱신)에서도 지연은 약 3초에서 머문다. scan catch-up이 키당 한 번만 보내기 때문이며, 끝나면 수 초 안에 비워진다.
- **1분 넘게 단절돼도 데이터 손실 없이 수렴한다.** 단절 중에는 LST가 멈춰 safe-LUT가 고정되므로 tombstone이 보존되고, 60초가 지나면 `ALARM` 로그가 남는다. 복구되면 링(4M 안)이나 SCAN(링 초과)으로 LST 이후 변경을 보내고, LWW로 병합한다. 단절이 얼마나 길든 같은 경로이며, 시간은 단절 중 바뀐 **레코드 수**에 비례한다(쓰기 횟수가 아니다).
- **클러스터(DC당 3노드, RF 2)**: `steady`, `oneway`, `bidir`를 각 30초 돌렸다(`perf_results/cluster/`).

  | 시나리오 | 쓰기 | 복제 지연 p50 / p99 | 수렴 |
  |---|---|---|---|
  | steady (2만/s × 2 DC) | 4.0만/s | 7.4ms / 19.7ms | ✅ |
  | oneway (최대) | 7.7만/s | 6.4ms / 15.3ms | ✅ |
  | bidir (최대) | 10.9만/s | 8.9ms / 17.1ms | ✅ |

  - 최대 부하에서도 backlog가 쌓이지 않는다. 데몬 3개가 나눠 보내기 때문이다.
  - 쓰기 상한은 RF 2 복제와 단일 부하 발생기에서 정해졌다.
  - 단일 노드보다 지연이 몇 ms 늘었다. 원인은 수신 측 proxy 한 번(노드의 2/3)과 replica 쓰기다.
- 개선 이력은 `perf_results/history.csv`에 남아 있다. 순서는 baseline → pipelined → concurrent-apply+scan-catchup → v1-full이다.
  - WAN 전송량: 9천 → 5.8만 rec/s(파이프라이닝)
  - 과부하 지연 p99: 23초 → 3.5초(apply pool과 scan catch-up)
  - 단절 후 재연결: 4.7초 → 0.8초

### 5.1 장시간(60분 이상) 단절 (`--long-outage`)

**60분을 실제로 기다리지 않는다.** 장시간 단절의 영향은 경과 시간이 아니라 그동안 **쌓인 변경량**과 **만료된 레코드**로 정해진다. 데몬과 서버에는 "1시간 지나면 포기"하는 타이머가 없다. 그래서 `tools/long_outage.py`는 시간을 압축한다.

- 실제 iptables blackhole을 `--long-outage N`분(기본 4분) 동안 건다.
- 그동안 DC당 1시간 분량의 혼합 부하를 넣는다(`--long-workers`×`--long-rate`). 구성은 갱신 40%, TTL 연장 갱신 15%, 삭제 10%, bin 삭제 7%, touch 6%, 카운터 10%, 단절 중 만료될 짧은 TTL 레코드 12%다.
- TTL을 단절 시간에 맞춰 줄여 시드 레코드 일부가 **단절 중에 실제로 만료**되게 한다.
- 서버를 작은 링(`--long-ring`, 기본 262,144)으로 재기동해 **링 overflow → SCAN catch-up** 경로를 반드시 탄다. 실제 1시간 단절이면 운영 부하에서 4M 링도 넘기 때문이다. 끝나면 기본 링으로 되돌린다.
- 30초마다 lag, 연결 상태, objects, tombstones, 메모리를 기록한다(`perf_results/long-outage-<시각>/timeseries.csv`). 복구 후에는 다음을 검사한다.
  - 수렴: 레코드 수와 체크섬
  - TTL 일치: 2,000건 표본
  - tombstone 회수
  - 카운터 손실

결과(2026-12-07, 단절 4분, DC당 6천 ops/s, 레코드 10만 건 시드):

| 항목 | 값 |
|---|---|
| 단절 중 연산 | DC당 **144만 건**(= 60분 동안 DC당 400 ops/s와 같은 양) |
| 단절 중 만료 | DC당 약 10.1만 건 |
| 복구 직전 lag / tombstone | 242초 / DC당 약 1.5만 개 |
| 링 backlog | 139만 > 링 26만 → **SCAN catch-up**(바뀐 레코드 17만~24만 건, 3.3초) |
| 재연결 / **수렴** | 0.8초 / **복구 후 6.1초**, 22.2만 건 일치 ✅ |
| TTL 불일치 | **0** / 1,715 |
| tombstone 회수 | 수렴 5초 뒤 0개 |
| 카운터 | 양쪽 증가 28.8만 회 중 **14.4만 회 손실**(한쪽 몫, LWW 한계) |

단절이 더 길어지면 다음과 같이 된다.
- **복구 시간**은 단절 중 바뀐 **서로 다른 레코드 수**에 비례한다. 쓰기 횟수가 아니다. 이 호스트에서 SCAN은 약 7만 rec/s였다. 예를 들어 1,000만 건이 바뀌었다면 수 분이 걸리고, WAN RTT가 크면 5장의 전송 상한이 적용된다.
- **데몬 메모리는 늘지 않는다.** 단절 중 큐에 쌓지 않고, 복구 때 LST 이후를 SCAN하기 때문이다. LST는 checkpoint되므로 단절 중 데몬이 재시작돼도 같다.
- **tombstone은 단절 내내 보존된다.** safe-LUT가 고정되기 때문이다. 메모리 증가는 단절 중 삭제된 **서로 다른 키 수**에 비례한다. 레코드 삭제는 인덱스 64B와 floor bin 하나를 남긴다. `xdr-bin-tombstone-ttl` 같은 시간 기반 강제 회수는 하지 않는다. 그래서 며칠짜리 단절에도 삭제가 부활하지 않는다. 대신 **삭제가 많으면 stop-writes까지 커질 수 있으므로** 메모리를 모니터링해야 한다(`ALARM` 로그, `tombstones` 지표).
- 상대 DC를 **영구히 잃으면**, 새 DC를 붙여 전량 재동기화(remote epoch 변경 → `resync_all`)가 끝날 때까지 tombstone이 회수되지 않는다. peer는 최소 1개가 있어야 한다.
- **카운터와 CDT**는 단절이 길수록 손실이 커진다. 6장을 참고한다.

## 6. 알려진 한계 / 다음 과제

- **카운터와 CDT의 동시 연산**은 LWW라 한쪽 결과만 남는다. 예: 양쪽에서 동시에 `increment`하면 하나는 사라진다. CRDT 카운터는 미구현이다.
- **UDF로 레코드를 삭제**하면 floor 없이 bin 단위 tombstone만 남는다. 그래서 UDF 삭제 뒤 도착한 다른 bin의 오래된 쓰기는 살아남을 수 있다.
- **batch 삭제와 내부 삭제**는 XDR ns에서 FORBIDDEN이다. 클라이언트의 단건 delete는 지원한다.
- **truncate와 eviction은 전파하지 않는다.** XDR ns에서 eviction은 기동 단계에서 거부한다.
- **검증 범위**: 2-DC다. 각 DC는 단일 노드 또는 3노드 클러스터(RF 2)였고, memory 엔진을 썼다. 6대도 구조는 같지만 이 저장소에서 6대로 테스트하지는 않았다. 3개 이상 DC(peer 여러 개)는 코드상 지원하지만 테스트하지 않았다.
- **수신 측 proxy**: 받은 쓰기를 로컬 노드에 보내므로, master가 아닌 레코드는 노드 간 proxy를 한 번 거친다(6대면 약 5/6). partition map을 보고 master로 바로 보내는 최적화는 다음 과제다.
- **Strong Consistency 모드**는 대상이 아니다(AP 네임스페이스 전제).
- **링(기본 4M 엔트리, 메모리)**: overflow나 재시작 시 LST 기반 SCAN으로 메운다.
  - SCAN 응답은 파티션당 20만 건이 상한이다. 넘는 파티션은 마지막 digest부터 이어서 스캔하므로 파티션 크기에 제한은 없다.
  - SCAN은 레코드 LUT로 거르므로 ns 인덱스 전체를 훑는다. 수억 건 규모에서는 catch-up 스캔 비용을 따로 검증해야 한다.
- **WAN 전송 상한**: 하나의 TCP 연결에 RTT 50ms를 걸면 SCAN 모드에서 약 4~5만 rec/s가 한계였다. 그보다 많이 쓰면 지연이 길어진다(수렴은 한다). 더 필요하면 peer당 다중 스트림을 고려한다.
- **보안**: 데몬 사이 통신에 TLS와 인증이 없다. 내부망에서만 써야 한다.
- **시계**: DC 간 시계 오차가 크면 "최신"의 정의가 그만큼 흔들린다.
  - 로컬 쓰기는 기존 bin LUT가 현재 시각보다 60초 넘게 앞서 있으면 거부된다(skew 상한).
  - NTP 동기화가 전제다.
- 빌드된 서버의 버전 문자열은 `git describe` 때문에 `7.2.0.19`로 보인다. 소스는 8.1.2.5 커밋이다.

## 7. 모니터링 (Prometheus)

모든 데몬이 `http://<node>:9146/metrics`(`metrics-listen`)에서 Prometheus 텍스트 포맷을 낸다. 모든 시계열에는 `dc`, `namespace`, `node`(node-id) 라벨이 붙고, 원격 DC별 시계열에는 `peer` 라벨이 더 붙는다. 다음 파일을 함께 제공한다.

| 파일 | 내용 |
|---|---|
| `monitoring/prometheus.yml` | scrape 설정 예시. DC마다 모든 노드를 대상으로 적는다(6대 × 2 DC = 12 대상). |
| `monitoring/alerts.yml` | 알림 규칙 12개. `promtool check rules`로 검증했다. |
| `monitoring/grafana-dashboard.json` | Grafana 대시보드(패널 16개, DC 변수). Grafana에서 Import하면 된다. |
| `docker-compose.cluster.yml` `--profile monitoring` | 클러스터 베드용 Prometheus. 호스트 포트는 열지 않는다. 수집과 규칙 평가는 테스트로 확인한다. |

**주요 메트릭** (접두사 `aerospike_ce_xdr_`):

| 메트릭 | 종류 | 의미 |
|---|---|---|
| `peer_connected{peer}` | gauge | 원격 DC 연결 여부 |
| `peer_lag_seconds{peer}` | gauge | 이 노드의 전송 지연(now − 발행 LST) |
| `peer_cluster_lag_seconds{peer}` | gauge | 이 클러스터에서 가장 느린 노드의 지연 |
| `peer_inbound_lag_seconds{peer}` | gauge | 원격 클러스터가 우리에게 보내는 지연(원격이 알려준 값) |
| `peer_nodes_reporting{peer}` / `cluster_size` | gauge | 진행을 기록하는 노드 수 / 클러스터 노드 수. 다르면 데몬이 빠진 노드가 있다는 뜻이다. |
| `master_partitions` | gauge | 이 노드가 master인(=보내는) 파티션 수. DC 합계는 4096이다. |
| `peer_handoff_pending_partitions{peer}` | gauge | 넘겨받았지만 아직 보내지 않은 파티션 수 |
| `safe_lut_lag_seconds` | gauge | safe point의 나이. 이보다 젊은 툼스톤은 보존된다. |
| `tombstones`, `tombstones_raided_total` | gauge / counter | 이 노드의 툼스톤 수, 회수된 툼스톤 수 |
| `peer_records_shipped_total`, `peer_bins_shipped_total`, `peer_batches_total` | counter | 전송량 |
| `inbound_records_total{result=applied\|lost_conflict\|rejected\|retry}` | counter | 수신 결과. `lost_conflict`는 로컬이 더 최신이었다는 뜻으로 정상이다. |
| `peer_recoveries_total{kind=lst\|handoff}`, `peer_scan_catchups_total`, `peer_ring_gaps_total` | counter | 복구 경로가 동작한 횟수 |
| `peer_errors_total`, `peer_rejected_total` | counter | 링크·전송 실패, 원격이 영구 거부한 레코드 |
| `peer_ring_backlog{peer}`, `ring_overwritten_total` | gauge / counter | 링에 밀린 양, 덮어쓴 양 |
| `peer_full_resync{peer}`, `paused`, `up`, `uptime_seconds`, `build_info{version}` | gauge | 상태, 데몬 버전(`aerospike-ce-xdr --version`, `--stats`의 `version`) |

**알림 규칙**(`alerts.yml`):

| 알림 | 조건 |
|---|---|
| `CeXdrDaemonDown` | scrape 실패 1분 |
| `CeXdrPeerDisconnected` | 원격 연결 끊김 1분 |
| `CeXdrLagHigh` | 지연 60초 초과 2분 |
| `CeXdrLagCritical` | 지연 15분 초과 5분 |
| `CeXdrNodeNotReporting` | 진행을 기록하는 노드 수 < 클러스터 크기, 5분 |
| `CeXdrSafePointStuck` | safe point 1시간 정지, 10분 |
| `CeXdrHandoffStuck` | 넘겨받은 파티션 미전송, 10분 |
| `CeXdrRecordsRejected` | 원격이 레코드를 거부 |
| `CeXdrShipErrors` | 전송 실패가 계속됨 |
| `CeXdrInboundRetries` | 수신 적용이 계속 재시도됨 |
| `CeXdrFullResync` | 원격 클러스터 데이터 유실로 전량 재전송 중 |
| `CeXdrPaused` | 관리자 일시정지 10분 |

서버 자체 지표(메모리, stop-writes, 네임스페이스 통계)는 공식 **aerospike-prometheus-exporter**(CE에서도 동작, 기본 포트 9145)로 함께 수집한다. 장시간 단절 중에는 `tombstones`와 서버의 메모리 사용률을 같이 봐야 한다(5.1절).

## 8. 패키지와 릴리스

서버(패치 적용)와 데몬을 배포판별 설치 패키지로 만든다. **버전은 하나뿐이다.** 기반 CE 서버 버전이 곧 릴리스 버전이다.

| 파일 | 내용 |
|---|---|
| `VERSION` | 고정한 CE 버전 = 릴리스 버전 = 패키지·데몬 버전 (현재 `8.1.2.5`, 태그 `v8.1.2.5`). 같은 서버 버전에서 XDR만 고쳐 다시 낼 때는 `8.1.2.5-2`처럼 패키지 리비전을 붙인다(없으면 1). |
| `packaging/server.commit` | 그 버전을 빌드할 upstream 커밋(`36bd2daa`, "Publish CE v8.1.2.5 to master") |

- **최신 CE 확인.** `packaging/update_server.sh`가 upstream `master`의 "Publish CE vX to master" 커밋에서 최신 공개 CE를 찾는다. `--apply`를 주면 `VERSION`과 `server.commit`을 그 버전으로 고정한다. 그다음 `patches/ce-xdr.patch`를 새 버전에 맞추고 테스트를 다시 돌려야 한다.
- **8.2.0.0을 쓰지 않는 이유.** upstream에는 `v8.2.0.0` 태그도 있지만, 그 태그의 jemalloc submodule 커밋이 공개 저장소에 없어 빌드할 수 없다. bare 태그 `8.2.0.0`도 8.1.2.5 커밋을 가리키는 다음 릴리스 표시일 뿐이다. 그래서 현재 공개된 최신 CE는 8.1.2.5다(2026-12-07 확인).

| 패키지 | 내용 | 버전 (deb / rpm) |
|---|---|---|
| `aerospike-ce-xdr-server` | 패치된 `asd`와 upstream과 같은 파일 구성(`aerospike.service`, `/etc/aerospike/aerospike.conf`, `/opt/aerospike/...`, `aerospike` 사용자 생성). 예시 `/etc/aerospike/sample/aerospike_ce_xdr.conf`, `/opt/aerospike/doc/ce-xdr.patch` 추가. `aerospike-server-community`를 대체(Provides/Conflicts/Replaces) | `8.1.2.5-1` / `8.1.2.5-1.el9` |
| `aerospike-ce-xdr` | `/usr/bin/aerospike-ce-xdr`, `aerospike-ce-xdr.service`(DynamicUser, 자동 enable 안 함), conffile `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf`(필수 3줄을 채우기 전에는 기동 거부), `/usr/share/doc/aerospike-ce-xdr/monitoring/` | `8.1.2.5-1` / `8.1.2.5-1.el9` |

- `asd --version`과 `asinfo -v build`는 upstream과 똑같이 `8.1.2.5`를 돌려준다(도구 호환, 빌드 SHA는 upstream 커밋).
- `aerospike-ce-xdr --version`과 메트릭 `build_info{version}`은 패키지 버전 `8.1.2.5-1`을 보여준다.
- 패키지 이름이 달라서 stock 저장소의 `apt upgrade`/`dnf upgrade`가 패치 서버를 조용히 덮어쓰지 못한다.
- XDR을 켜지 않은 namespace(`conflict-resolve-writes` 없음)는 stock CE와 똑같이 동작한다.
- 빌드 텔레메트리(`AEROSPIKE_TELEMETRY`)는 끈다.

```bash
packaging/build_packages.sh                 # ubuntu24.04 (기본)
packaging/build_packages.sh all             # ubuntu22.04 ubuntu24.04 debian12 el9
packaging/smoke_test.sh all                 # 깨끗한 컨테이너에 설치 → 버전 확인 → asd(XDR ns) + 데몬 기동 → /metrics 확인
# 결과: dist/8.1.2.5/aerospike-ce-xdr-server-8.1.2.5-1-ubuntu24.04-amd64.deb,
#       dist/8.1.2.5/aerospike-ce-xdr-8.1.2.5-1-ubuntu24.04-amd64.deb, ..., SHA256SUMS
```

- 서버는 항상 고정 커밋의 깨끗한 checkout(`temps/pkg-src/`, 최초 1회)에 `patches/ce-xdr.patch`를 적용해 빌드한다. 개발용 `temps/aerospike-server`는 쓰지 않는다.
- 각 배포판 컨테이너 안에서 빌드하므로 의존성(`Depends`/`Requires`)은 그 배포판 기준으로 계산된다.

**릴리스.** 태그 `v<VERSION>`을 push하면 `.github/workflows/release.yml`이 실행된다. 4개 배포판을 빌드하고 smoke test를 거친 뒤 GitHub Release에 패키지, `SHA256SUMS`, 설치 안내(`packaging/release_notes.sh`)를 올린다. 태그가 `VERSION`과 다르면 실패한다. Actions 화면에서 수동 실행하면 Release 없이 artifact만 만든다.

```bash
git tag v8.1.2.5 && git push origin master v8.1.2.5
# XDR 수정만 다시 낼 때: echo 8.1.2.5-2 > VERSION; git commit -am "8.1.2.5-2"; git tag v8.1.2.5-2; git push origin master v8.1.2.5-2
```

**설치(양쪽 DC의 모든 노드).**

```bash
sudo apt install ./aerospike-ce-xdr-server-8.1.2.5-1-ubuntu24.04-amd64.deb ./aerospike-ce-xdr-8.1.2.5-1-ubuntu24.04-amd64.deb
# el9: sudo dnf install ./aerospike-ce-xdr-server-8.1.2.5-1-el9.x86_64.rpm ./aerospike-ce-xdr-8.1.2.5-1-el9.x86_64.rpm
```

1. `/etc/aerospike/aerospike.conf`: `xdr { src-id N }`(DC 안에서는 같게, DC마다 다르게)와 복제할 namespace에 `conflict-resolve-writes true`를 넣고 `systemctl restart aerospike`. 링 크기 등 서버 환경 변수는 `/etc/sysconfig/aerospike`에 넣는다.
2. `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf`: `dc-name`, `namespace`, `peer <원격 DC> host:3100,...`.
3. `systemctl enable --now aerospike-ce-xdr`. DC 사이에 TCP 3100을 열고, 외부 Prometheus가 각 노드의 :9146/metrics를 수집(pull)하게 한다(7장).

stock CE 8.1.2.5 노드에 설치하면 deb는 그 자리에서 교체된다(`aerospike-server-community` 제거, 데이터와 conffile 유지). el9에서는 `dnf swap aerospike-server-community ./aerospike-ce-xdr-server-...rpm`을 쓴다.
