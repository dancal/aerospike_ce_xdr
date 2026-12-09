# Aerospike CE XDR (aerospike-ce-xdr)

[English](README.md) | **한국어**

Aerospike Community Edition(8.1.2.5)에 **양방향(active-active) XDR**을 붙인 구현이다.

- **구성**: 서버에는 최소 패치만 넣는다. 실제 전송은 노드마다 붙는 데몬 **`aerospike-ce-xdr`(C++17)**가 맡는다. 서버 패치만으로는 복제되지 않으므로 **두 가지 모두 필요하다**.
- **충돌 해결**: bin 단위 LWW(last-writer-wins). 삭제는 tombstone으로 전파한다.
- **클러스터**: DC당 N대(예: 6대)를 지원하며, 노드마다 데몬 1개를 둔다. 받은 쓰기는 **파티션 master 노드에 직접** 적용한다(proxy 없음).
- **CE 제한 해제**: 서버 패치가 Community Edition 빌드의 제한을 올린다 — 클러스터 노드 8대 → **256대**, namespace 2개 → **32개**, 노드당 저장 용량 제한(5 TiB ÷ 8)은 **없앤다**(3.2절).
- **스토리지**: memory 엔진과 영속 구성(`device`, memory + file) 모두 지원한다. 재시작(cold start)하면 XDR 상태도 파일에서 되살린다(3.1절).
- **WAN(바다 건너 IDC)**: 데몬 사이 링크는 **TLS 1.3 + DC 쌍별 사전 공유 키(PSK)**(인증서 불필요, 원하면 인증서도 가능), **zstd 압축**, **변경된 bin만 보내는 delta**, varint 패킹, peer당 **다중 스트림**과 깊은 파이프라이닝을 쓴다(3.3절).
- **모니터링**: 각 데몬이 `:9146/metrics`를 열고, Prometheus가 수집(pull)한다.
- **배포**: 배포판별 deb/rpm 패키지 두 개(`aerospike-ce-xdr-server`, `aerospike-ce-xdr`)를 GitHub Release로 낸다(8장). 버전은 CE 버전 하나(`VERSION`)다.
- **검증**: 변경은 `./verify.sh` 하나로 확인한다 — 단위 테스트와 퍼저, CE 제한을 넘는 구성, 네 가지 베드의 통합 테스트, sanitizer, 무작위 장애 + 오라클, 메모리, 롤링 업그레이드, 데이터 파일 호환, 성능, 패키지(2.1절, 결과는 4장).

```
        DC1 (src-id 1)                                   DC2 (src-id 2)
 ┌──────────────────────────────┐               ┌──────────────────────────────┐
 │ node 1                       │               │                       node 1 │
 │  asd ◀─loopback─▶ ce-xdr  ◀──┼─ TLS  :3100 ──┼──▶ ce-xdr ◀─loopback─▶ asd   │
 │ node 2                       │               │                       node 2 │
 │  asd ◀─loopback─▶ ce-xdr  ◀──┼───────────────┼──▶ ce-xdr ◀─loopback─▶ asd   │
 │ ... node N (same)            │               │            (same) node N ... │
 └───────────────────┬──────────┘               └──────────┬───────────────────┘
                     │ :9146/metrics                :9146  │
                     └──────────────▶ Prometheus ◀─────────┘
 asd = aerospike-ce-xdr-server (patched CE)   ce-xdr = aerospike-ce-xdr daemon
```

**설계 문서**:
- [docs/DESIGN.ko.md](docs/DESIGN.ko.md): 구현된 설계. 구성도, 데이터 모델, 병합 규칙, 프로토콜, 클러스터, 장애 처리, 배포를 다룬다.
- [reports/](reports/): EE XDR 조사와 원래 계획. Part D에 계획 대비 변경을 정리했다.

## 1. 디렉터리

| 경로 | 내용 |
|---|---|
| `temps/aerospike-server/` | CE 서버 소스(저장소에 포함하지 않음). `build_server.sh`가 처음 실행될 때 8.1.2.5 태그를 받아 로컬 브랜치 `ce-xdr`에 패치를 적용한다. |
| `patches/ce-xdr.patch` | 서버 패치 전체(base: 태그 `8.1.2.5`, "Publish CE v8.1.2.5 to master") |
| `daemon/` | 데몬 소스(`src/*.cc,h`, `Makefile`) — 의존성은 OpenSSL과 zstd뿐 |
| `docker/` | `builder`(서버 빌드), `aerospike`(서버 런타임), `daemon`, `tests`, `nettools`, `devbuild`(데몬 단위 테스트·sanitizer 빌드) Dockerfile |
| `config/dc{1,2}/` | 단일 노드 베드의 `aerospike.conf`, `aerospike-ce-xdr.conf` |
| `config/cluster/dc{1,2}/` | 클러스터 베드(DC당 3노드, RF 2) 설정 — DC 안의 모든 노드가 같은 파일을 쓴다 |
| `docker-compose.yml` | 2 DC × (서버 + 사이드카) 테스트 베드, 프로젝트명 `aerospike-ce-xdr` |
| `docker-compose.cluster.yml` | 2 DC × 3노드 클러스터 베드, 프로젝트명 `aerospike-ce-xdr-cluster` (+ `monitoring` 프로파일: Prometheus) |
| `monitoring/` | Prometheus 설정 예시, 알림 규칙(`alerts.yml`), Grafana 대시보드(`grafana-dashboard.json`) |
| `verify.sh` | **변경 검증을 한 번에 돌리는 스크립트**(2.1절). 결과는 `logs/verify/`(저장소에 포함하지 않음) |
| `tests/` | pytest 통합 테스트 77개(공통 46개 + 단일 노드 베드 전용 11개 + 클러스터 베드 전용 17개 + 10노드 베드 전용 2개 + 메모리 검사 1개, 실제 75초 네트워크 단절 포함), `netfault.py`(장애 주입) |
| `tests/chaos.py`, `tests/scenario.py` | 무작위 워크로드 + 오라클 + 무작위 장애 주입. 혼돈 테스트(`test_zzz_chaos.py`)와 업그레이드·스토리지 시나리오가 함께 쓴다 |
| `tests/upgrade/` | 롤링 업그레이드(`upgrade.sh`), 데이터 파일 호환(`storage.sh`: 순정 CE 데이터 인수, XDR 끄기, 순정 CE로 되돌리기, 이전 릴리스가 쓴 파일) |
| `tests/san/` | sanitizer로 빌드한 데몬으로 베드를 띄우는 compose 오버라이드(ASan/UBSan/LSan, TSan × 두 베드) |
| `daemon/tests/` | 데몬 단위 테스트(전송 계층, 설정 파서)와 코덱 퍼저 — `make check`(ASan/UBSan) |
| `tools/build_ref.sh` | 이전 릴리스(git ref)와 순정 CE의 이미지를 만든다(업그레이드·롤백 시나리오용, `temps/ref/`) |
| `docker-compose.cluster6.yml`, `config/cluster6/` | DC당 6노드 베드 — 클러스터 베드에 n4~n6을 얹는 오버라이드 |
| `docker-compose.cluster10.yml`, `config/cluster10/` | DC당 10노드 베드 — n4~n10을 얹는 오버라이드. **CE가 허용하는 것보다 큰 구성**이다(10노드, mesh seed 10개, namespace 3개) |
| `tests/limits/` | CE 제한을 넘는 구성 확인(`limits.sh`): 9노드가 seed 9개, namespace 3개, 노드당 4 TiB 파일로 한 클러스터를 이루는지, 순정 CE는 같은 설정을 거부하는지(`--stock`), 순정 CE 8노드 클러스터를 한 대씩 이 서버로 바꿔 10노드까지 키울 수 있는지(`--grow`) |
| `.github/workflows/ci.yml` | push·PR마다 `./verify.sh quick` |
| `run_performance.sh`, `tools/perf.py`, `tools/long_outage.py` | 성능/복원력 벤치마크, 장시간 단절 테스트 — 결과는 `perf_results/`(저장소에 포함하지 않음) |
| `docker/nettools.Dockerfile` | 장애 주입용 iptables/tc 이미지(`aerospike-ce-xdr-nettools`) |
| `tools/xdr_meta.py` | 레코드의 bin별 LUT/src/tombstone 메타 덤프(디버깅) |
| `tools/bench.py` | 간이 처리량/지연 측정 |
| `docs/DESIGN.md`, `docs/DESIGN.ko.md` | 구현 기준 설계서(구성도·데이터 모델·프로토콜·클러스터·배포), 영문과 한글 |
| `reports/` | EE XDR 조사 보고서와 원래 개발 계획(Part D: 계획 대비 변경) |
| `VERSION`, `packaging/server.commit` | 고정한 CE 서버 버전(= 릴리스 버전)과 그 upstream 커밋 |
| `CHANGELOG.md` | 버전별 변경 내역(영문). 릴리스 노트에 해당 버전 항목이 들어간다 |
| `packaging/`, `.github/workflows/release.yml` | deb/rpm 패키지 빌드, 설치 smoke test, GitHub Release 자동화(8장) — 결과는 `dist/`(저장소에 포함하지 않음) |

## 2. 빌드·실행·테스트

이 장은 docker 테스트 베드 기준이다. 실제 서버에 설치하는 방법은 8장(패키지)을 본다.

```bash
# 1) 서버 빌드 → aerospike-ce-xdr-server:latest   (로그: logs/build.log)
#    최초 실행 시 CE 8.1.2.5 소스 clone + patches/ce-xdr.patch 적용 + builder 이미지 빌드
./build_server.sh

# 2) 데몬/테스트 이미지 빌드 + 기동 (호스트 포트는 하나도 열지 않음)
tools/gen_test_keys.sh          # 테스트 베드 peer 링크 비밀 → config/tls/ (최초 1회, git 제외)
                                #   단일 베드: 사전 공유 키(PSK), 클러스터 베드: 인증서
docker compose build
docker compose up -d

# 3) 통합 테스트 (aerospike-ce-xdr-net 안에서 실행, 장애 테스트를 위해 docker.sock 마운트)
docker build -t aerospike-ce-xdr-nettools:latest -f docker/nettools.Dockerfile docker   # 최초 1회
docker compose --profile test run --rm tests                         # 전체(~4분)
docker compose --profile test run --rm tests pytest -m "not slow"    # 단절·혼돈 테스트 제외(~1.5분)

# 3-1) 클러스터 베드(DC당 3노드, RF 2) + Prometheus — 3.2절, 7장
docker compose -f docker-compose.cluster.yml --profile monitoring up -d --wait
docker compose -f docker-compose.cluster.yml --profile test run --rm tests   # 클러스터 전용 포함(~6분)

# 4) 성능 테스트 (5장)
./run_performance.sh            # 표준 (~8분)
./run_performance.sh --quick    # 짧게 (~3분)
./run_performance.sh --full     # 60초 부하 + 링 overflow 단절 시나리오 (~9분)
./run_performance.sh --long-outage 4   # 장시간 단절 압축 테스트 (~5분, 5.1절)
./run_performance.sh --scenarios ocean # 대양 횡단 링크(RTT 250ms, 손실 0.5%, 200Mbit/s) (5.2절)

# 상태 조회 / 일시정지(링크 단절 모사)
# (관리 포트 admin-listen :3101 — TLS를 켜면 peer 포트 3100은 관리 요청을 받지 않는다)
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --stats server-dc1:3101
docker run --rm --network aerospike-ce-xdr-net --entrypoint /usr/bin/aerospike-ce-xdr aerospike-ce-xdr-daemon:latest --pause server-dc1:3101 on|off

# 레코드 메타 확인 (해당 노드의 네트워크 네임스페이스에서 실행해야 함 — loopback 전용)
docker run --rm --network container:aerospike-ce-xdr-server-dc1 -v $PWD/tools:/t aerospike-ce-xdr-tests:latest \
    python /t/xdr_meta.py test <set> <key>

docker compose down            # 정리 (볼륨을 쓰지 않으므로 데이터도 컨테이너와 함께 사라짐)
```

호스트를 다른 서비스와 같이 쓰므로 컨테이너, 네트워크, 이미지, 볼륨 이름은 모두 `aerospike-ce-xdr` 접두사를 쓰고 호스트 포트는 열지 않는다.

| 구분 | 이름 |
|---|---|
| compose 프로젝트 / 네트워크 | `aerospike-ce-xdr` / `aerospike-ce-xdr-net` |
| 서버 컨테이너 (서비스·DNS) | `aerospike-ce-xdr-server-dc1/2` (`server-dc1/2`) |
| 데몬 컨테이너 (서비스) | `aerospike-ce-xdr-daemon-dc1/2` (`daemon-dc1/2`) |
| 데몬 바이너리 / 설정 | `/usr/bin/aerospike-ce-xdr` / `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf` |
| 이미지 | `aerospike-ce-xdr-{server,daemon,tests,builder,nettools,devbuild}:latest`, 패키지 빌더 `aerospike-ce-xdr-pkg-builder:<distro>`, 이전 릴리스 `aerospike-ce-xdr-{server,daemon}:ref-<버전>`, 순정 CE `aerospike-ce-xdr-server:stock` |
| peer 링크 키·인증서 (테스트 베드) | `config/tls/` (`tools/gen_test_keys.sh`가 생성, git 제외) → 데몬 `/etc/aerospike-ce-xdr/tls`, 테스트 `/tls` |
| 서버 내부 | 예약 set `_ce_xdr`(checkpoint, 클러스터 공유 메타), 환경 변수 `CE_XDR_RING_ENTRIES`·`CE_XDR_SCAN_MAX`, 예약 bin `__xdr_floor__` |
| 클러스터 베드 | 프로젝트·네트워크 `aerospike-ce-xdr-cluster(-net)`, 컨테이너 `aerospike-ce-xdr-cluster-{server,daemon}-dc{1,2}-n{1..3}`(6노드 베드는 `n{1..6}`, 10노드 베드는 `n{1..10}`), `aerospike-ce-xdr-cluster-prometheus` |
| 제한 확인 베드(`tests/limits/`) | 프로젝트·네트워크 `aerospike-ce-xdr-limits(-net)`, 컨테이너 `aerospike-ce-xdr-limits-n{1..9}`, `aerospike-ce-xdr-limits-{check,stock}` |

### 2.1 변경 검증 (`verify.sh`)

코드, 서버 패치, 설정, 문서를 고친 뒤에는 `verify.sh` 하나로 확인한다. 단계마다 베드를 새로 띄우고, 한 단계가 실패해도 나머지를 끝까지 돌린 뒤 요약을 낸다(하나라도 실패하면 종료 코드 1). 결과는 `logs/verify/<시각>/summary.txt`와 단계별 디렉터리(pytest 출력, 모든 컨테이너 로그)에 남는다. 베드를 이름으로 공유하므로 한 번에 하나만 실행된다(두 번째 실행은 바로 거절된다).

```bash
./verify.sh quick                 # 작은 수정: 정적 검사 + 단위 테스트 + 빌드 + CE 제한 확인 + 빠른 스위트 (~3분)
./verify.sh                       # standard: 데몬·서버 패치를 고쳤을 때의 기본 (~30분)
./verify.sh full                  # 릴리스 전, CE 버전을 올린 뒤, 파일 형식·프로토콜을 건드린 뒤 (~75분)
./verify.sh soak --minutes 60     # 무작위 장애를 오래 + 메모리 검사
./verify.sh asan upgrade          # 단계를 골라서 (--list: 레벨별 단계)
./verify.sh chaos --seed 12345    # 실패한 혼돈 테스트를 같은 시드로 다시
```

| 단계 | 확인하는 것 | quick | standard | full |
|---|---|:-:|:-:|:-:|
| `static` | `VERSION`·`CHANGELOG.md`·`patches/ce-xdr.patch`(= 서버 트리의 diff, 깨끗한 CE 소스에 적용됨)의 일치, 스크립트·compose 파일 문법, **데몬 설정 키가 모두 두 README(영문·한글)와 패키지 설정 예시에 있는지**, 영문·한글 문서(README, DESIGN)의 구조가 같은지, 테스트 수집 | ● | ● | ● |
| `unit` | 데몬이 경고 없이 빌드되는지(`-Werror`), 단위 테스트 3개(전송 계층, 설정 파서 159개 검사, 코덱 퍼저 2개 시드)를 ASan/UBSan/LSan으로, **패키지 설정 예시의 모든 줄과 베드 설정이 실제로 로드되는지**(`--check-config`) | ● | ● | ● |
| `build` | 이 트리로 서버·데몬·테스트 이미지를 만들고, 이미지가 `VERSION`을 보고하는지, 빌드한 서버 트리가 패치 파일과 같은지 | ● | ● | ● |
| `limits` | **CE 제한을 넘는 구성**: 서버 9대가 mesh seed 9개, namespace 3개, 노드당 4 TiB(희소 파일, RF 2 → unique data 1 TiB)로 한 클러스터를 이루고 세 namespace 모두 읽고 쓰는지. 대조로 순정 CE가 같은 설정을 seed·namespace·용량 각각 때문에 거부하고, 셋 다 한도 안이면 기동하는지(순정 CE 이미지가 있을 때, `full`에서는 항상). `full`에서는 **순정 CE 8노드 클러스터에서 넘어오는 길**도 본다: 9번째 노드가 거부되고 기존 8대는 그대로인지, 8대를 한 대씩 이 서버로 바꾼 뒤 9·10번째 노드가 들어오는지, 단계마다 레코드가 모두 있는지 | ● | ● | ● |
| `single-fast` / `single` | 단일 노드 베드 스위트(빠른 것만 / 전체: 75초 단절, 혼돈 1라운드 포함) | ● | ● | ● |
| `cluster` | 3+3 노드 베드 스위트 전체(Prometheus 규칙 평가, 혼돈 1라운드 포함) | | ● | ● |
| `asan`, `tsan` | 데몬을 ASan+UBSan+LSan / TSan으로 빌드해 단일 노드 베드 스위트 전체와 혼돈 테스트를 돌린다. 보고 0건, 모든 데몬의 종료 코드 0이어야 한다 | | ● | ● |
| `chaos` | 혼돈 테스트를 두 베드에서 3라운드씩 더 | | ● | ● |
| `memory` | 같은 일을 6번 반복하는 동안 데몬 메모리·fd·스레드와 서버 힙이 늘지 않는지 | | ● | ● |
| `cluster6` | 6+6 노드 베드 스위트 전체 | | | ● |
| `cluster10` | 10+10 노드 베드(namespace 3개) 스위트 전체 — CE가 허용하는 8노드·namespace 2개를 넘는 클러스터에서 복제, 장애, 노드 재시작, 혼돈 테스트 | | | ● |
| `asan-cluster`, `tsan-cluster` | sanitizer 데몬으로 클러스터 베드(직접 적용, handoff 경로) | | | ● |
| `upgrade` | 이전 릴리스와 마지막 태그에서 이 트리로 **쓰기 부하 중 롤링 업그레이드**(옛 설정 파일 그대로) | | | ● |
| `storage` | 순정 CE 데이터 파일 인수, XDR 끄기·다시 켜기, 순정 CE가 XDR ns의 파일을 거부하는지, 이전 릴리스가 쓴 파일을 이 서버가 그대로 읽는지 | | | ● |
| `perf` | `run_performance.sh --quick` — 최근 8회 실행 중 가장 나쁜 값보다 25% 넘게 느려지면 실패 | | | ● |
| `packages` | 4개 배포판 패키지 빌드 + 깨끗한 컨테이너 설치 테스트 | | | ● |

혼돈 테스트(`tests/chaos.py`)는 양쪽 DC에서 쓰기 스레드가 put / bin 삭제 / remove / replace를 계속하는 동안 장애를 무작위로 넣는다: 데몬 일시정지·SIGKILL·재시작, DC 간 링크 차단·지연·손실, 노드 중지·강제 종료 후 복귀(클러스터 베드), 영속 서버 cold start(단일 노드 베드). 끝나면 장애를 모두 걷고 **오라클**로 판정한다.

- **한 DC만 쓰는 키**: 쓰는 쪽이 응답받은 연산으로 레코드의 최종 내용을 정확히 안다. 두 DC 모두 정확히 그 내용이어야 한다(유실, 되돌아감, 삭제된 레코드의 부활을 잡는다).
- **양쪽이 함께 쓰는 키**: 두 DC가 같아야 하고, bin마다 "두 DC 중 하나가 그 bin에 마지막으로 한 일"이어야 한다(LWW가 없던 값을 만들거나 옛 값을 꺼내 오지 않는지).
- 응답을 못 받은 연산(노드 중지, timeout)은 응답받을 때까지 다시 한다. 연산이 모두 멱등이고, 재시도 전에 클라이언트 timeout보다 길게 쉬므로 첫 시도가 재시도 뒤에 적용될 수 없다.
- 오라클 자체도 테스트한다(`test_chaos_oracle.py`: 몰래 바꾼 레코드, 부활, 지어낸 값, 두 DC의 불일치를 실제로 잡는지).
- 스케줄은 시드 하나에서 나온다. 실패하면 시드, 위반한 키, 그 키의 최근 연산 기록이 출력된다. `CHAOS_SEED`·`CHAOS_SECONDS`·`CHAOS_ROUNDS`로 다시 돌린다.

베드를 직접 띄워 일부만 돌릴 수도 있다.

```bash
docker run --rm -u $(id -u):$(id -g) -v $PWD:/repo -w /repo/daemon aerospike-ce-xdr-devbuild make check   # 단위 테스트 + 퍼저
docker compose --profile test run --rm -e CHAOS_SEED=12345 tests pytest -s test_zzz_chaos.py              # 혼돈 테스트
docker compose --profile test run --rm -e MEM_CYCLES=6 tests pytest -s test_zzz_memory.py                 # 메모리 검사
docker compose -f docker-compose.yml -f tests/san/single-asan.yml up -d      # ASan 데몬 (먼저 daemon에서 make SAN=asan)
tests/upgrade/upgrade.sh prev         # 이전 릴리스 → 이 트리 (v8.1.2.5 같은 git ref도 된다)
tests/upgrade/storage.sh stock        # adopt | xdr-off | stock | old-file
tests/limits/limits.sh --stock --grow # CE 제한을 넘는 9노드 + 순정 CE 대조 + 순정 CE 8노드 → 10노드
B="-f docker-compose.cluster.yml -f docker-compose.cluster6.yml"             # 6노드 베드 (cluster10.yml: 10노드 베드)
docker compose $B --profile monitoring up -d --wait && docker compose $B --profile test run --rm tests
```

## 3. 동작 원리

자세한 내용은 [docs/DESIGN.ko.md](docs/DESIGN.ko.md)에 있다. 요약은 다음과 같다.

- **버전과 병합**:
  - 전역 버전은 bin마다 붙는 **(LUT, src-id)**이고, LUT는 HLC(`max(now, 이전 lut + 1)`)다.
  - 원격에서 온 bin은 stamp가 더 클 때만 반영한다. 반영은 멱등이고 순서와 무관하다.
  - 삭제는 delete floor(`__xdr_floor__`)와 tombstone으로 남는다. 그래서 늦게 도착한 옛 쓰기가 레코드를 되살리지 못한다.
  - TTL은 레코드 LUT 기준 LWW다(TTL 단축도 전파된다).
- **서버 패치**(22개 파일):
  - namespace별 변경 링(master 쓰기만)
  - loopback 전용 제어 명령(PULL, READ_META, SCAN, SET_SAFE_LUT, STATUS, CLUSTER)
  - bin 단위 LWW와 tombstone
  - safe-LUT 기반 tomb raider
  - 영속 스토리지의 cold start에서 XDR 상태 복원
  - CE 빌드 제한 해제(노드 256대, namespace 32개, 노드당 용량 제한 없음 — 3.2절)
- **데몬**:
  - shipper: 링 → READ_META → BATCH(delta, 파이프라이닝, 다중 스트림, TLS + zstd)
  - receiver: apply pool로 동시 적용(파티션 master로 직접)
  - publisher: 클러스터 뷰, 진행 기록, safe-LUT
  - metrics: Prometheus `/metrics`
- **LST와 복구**: LST는 "이보다 이른 변경은 모두 반영됨"이라는 기준선이다. 다음 경우에는 LST 이후를 SCAN해 다시 보낸다.
  - 데몬이나 서버 재시작
  - 링 overflow
  - 전송 실패
  - 큰 backlog
  - 파티션 인계

  단절이 얼마나 길든 같은 경로를 탄다.
- **클러스터**:
  - 각 노드의 데몬은 자기 노드가 master인 변경만 보낸다.
  - 진행 상황은 `_ce_xdr` set에 공유한다.
  - 노드가 죽으면 새 master가 클러스터 floor부터 넘겨받은 파티션을 스캔한다.
  - tombstone은 양쪽 클러스터의 모든 노드가 반영한 뒤(safe-LUT)에만 지운다.

### 3.1 설정

**서버(`aerospike.conf`)**

```
xdr { src-id 1 }                      # DC마다 1~255, 서로 달라야 함
namespace test {
    conflict-resolve-writes true      # 이 ns를 CE XDR 대상으로 지정
    xdr-tomb-raider-period 5          # 초 (기본 120)
    storage-engine memory { ... }     # device, memory + file(영속)도 된다 — 아래 "영속 스토리지"
}
```

변경 링 크기는 서버 환경 변수 `CE_XDR_RING_ENTRIES`로 정한다(기본 4,194,304개, 112MiB/ns). compose에는 명시돼 있고, 패키지 설치에서는 `/etc/sysconfig/aerospike`에 넣는다. 링을 넘는 지연은 SCAN으로 메운다.

다음 경우에는 서버가 기동을 거부한다.
- XDR ns가 있는데 `src-id`가 없는 경우
- XDR ns에 eviction(`evict-indexes-memory-pct`, `evict-used-pct`)이 설정된 경우

XDR ns의 `conflict-resolution-policy`는 설정값과 관계없이 `last-update-time`으로 고정된다(기동 로그 `CE XDR enabled - src-id N, conflict-resolution-policy last-update-time`). 클러스터 안의 migration에서도 더 늦게 쓴 버전이 이기게 하기 위해서다(3.2절).

**영속 스토리지**(`storage-engine device`, `storage-engine memory { file ... }`): 노드를 재시작하면(cold start) 레코드와 함께 XDR 상태도 파일에서 되살린다. 누가 쓴 레코드인지(XDR 쓰기 여부), bin 스탬프, 삭제 cemetery가 그 대상이다. 데이터와 클러스터 epoch 레코드가 그대로 남으므로 상대 DC는 전량 재전송을 하지 않고, 이 노드의 데몬은 checkpoint 이후 변경만 다시 보낸다(`test_server_cold_start_keeps_xdr_state`). 이미 회수된 cemetery에 대한 주의 사항은 6장에 있다.

**큰 레코드**: 서버는 READ_META 응답을 약 8MiB(+레코드 1건)에서 끊고, 읽지 못한 digest는 데몬이 다시 요청한다. 그래서 배치 하나의 크기는 `batch-records`와 무관하게 수 MiB에 머물고, 레코드가 커도(최대 레코드 크기까지) 전송이 멈추지 않는다. ack를 기다리는 배치의 합계도 64MiB로 제한한다.

**데몬(`aerospike-ce-xdr.conf`)**

| 지시어 | 기본값 | 의미 |
|---|---|---|
| `dc-name`, `namespace` | 필수 | DC 이름(`peer`의 이름 포함)은 영문·숫자·`_` `-` `.`로 63자까지, namespace는 31자까지 |
| `aerospike` | 127.0.0.1:3000 | 로컬 노드(loopback이어야 함) |
| `listen` | 0.0.0.0:3100 | peer 수신 주소 |
| `admin-listen` | 127.0.0.1:3101 | STATS/PAUSE 관리 포트(`off`면 끔). TLS가 꺼져 있으면 peer 포트도 관리 요청을 받는다(호환). |
| `peer <name> <host:port>[,<host:port>...]` | ≥1 | 원격 DC의 aerospike-ce-xdr들 — **원격 클러스터의 모든 노드**를 적는다. 하나에 붙고 실패하면 다음으로 넘어간다. |
| `lst-margin-ms` | 2000 | 링에 아직 들어오지 않은 쓰기를 감안한 여유 |
| `pull-interval-ms` / `pull-max` | 20 / 20000 | |
| `batch-records` | 500 | READ_META와 BATCH의 레코드 수 상한(≤2000). 레코드가 크면 서버 응답 예산(약 8MiB)에서 먼저 끊긴다 |
| `max-inflight-batches` | 64 | peer당 ack 없이 보낼 수 있는 배치 수(파이프라이닝). 대양 횡단은 128~256 |
| `apply-threads` | 32 | 수신 쪽 apply pool 워커(로컬 연결) 수 |
| `scan-catchup-min-backlog` | 200000 | 링 backlog가 max(이 값, 레코드 수)를 넘으면 SCAN으로 따라잡는다(0이면 끔) |
| `heartbeat-ms` / `checkpoint-ms` / `safe-lut-period-ms` | 1000 | |
| `lag-alarm-ms` | 60000 | 초과하면 `ALARM` 로그(이 동안 tombstone 보존) |
| `stats-log-ms` | 10000 | 상태 요약을 로그에 남기는 주기 |
| `scan-pids-per-request` | 64 | 복구 SCAN 단위 |
| `peer-timeout-ms` | 10000 | 연결된 링크의 send/recv 타임아웃(blackhole 감지). 들어온 연결은 이 시간 안에 TLS 핸드셰이크와 HELLO를 마쳐야 한다(1000~3600000) |
| `connect-timeout-ms` | 3000 | |
| `reconnect-max-backoff-ms` | 1000 | |
| `metrics-listen` | 0.0.0.0:9146 | Prometheus `/metrics` 주소(`off`면 끔). 공식 aerospike-prometheus-exporter의 기본 포트(9145)와 겹치지 않게 했다. |
| `handoff-grace-ms` | 30000 | master가 바뀌어 더는 보낼 수 없게 된 변경이 있으면, 새 master가 복구 지점을 잡을 때까지 이 시간 동안 자기 LST를 그 아래에 둔다 |
| `departed-safe-grace-ms` | 60000 | 클러스터를 떠난 노드의 LST를 safe-LUT 계산에 이 시간만큼 더 반영한다 |
| `departed-retain-ms` | 3600000 | 떠난 노드의 LST를 복구 시작점 계산에 반영하고 기록을 남겨 두는 시간. 지나면 기록을 지운다 |
| `ship-local-bins-only` | false | true면 로컬 출처 bin만 보낸다(대역폭 절약). 다만 원격 출처 bin만 있는 레코드에 대한 touch와, 한쪽에서 만료된 레코드의 복원이 불완전해진다. |
| `peer-key <dc> <키파일> [<키파일> ...]` | 없음 | 그 DC와 공유하는 키(32바이트, 16진수 64자, `aerospike-ce-xdr --gen-key`). 주면 링크가 TLS 1.3 PSK다(3.3절). 첫 키로 접속하고, 적힌 키는 모두 받는다(키 교체) |
| `tls-cert` / `tls-key` / `tls-ca` | 없음 | 인증서 방식(선택). 셋 다 주면 `peer-key`가 없는 peer와는 mutual TLS로 붙는다. 하나만 주면 기동 거부 |
| `tls-min-version` | 1.3 | 인증서 링크만 `1.2`(ECDHE+AEAD 전용)를 허용할 수 있다. PSK는 항상 1.3 |
| `tls-name <dc> <name>` | DC 이름 | 인증서 방식에서 그 DC 인증서에 있어야 하는 DNS SAN/CN |
| `peer-allow <cidr>[,...]` | 모두 | 이 대역에서 온 peer 연결만 받는다(선택. 보통은 서버 방화벽으로 한다) |
| `max-connections` | 1024 | 동시에 받는 peer 연결 수 상한(8~65536). 넘으면 바로 끊고 `inbound_rejected_total{reason="limit"}`에 센다 |
| `compression` / `compression-level` | zstd / 3 | `off`면 압축 안 함. 양쪽 모두 켜져 있을 때만 쓴다 |
| `delta-ship` | true | 원격이 이미 가진 bin은 빼고 바뀐 bin만 보낸다(3.3절) |
| `peer-streams` | 2 | peer당 병렬 TCP(TLS) 연결 수. 대양 횡단은 4~8 |
| `tcp-buffer-bytes` | 0 | SO_SNDBUF/SO_RCVBUF(0이면 커널 자동 조정) |
| `tcp-congestion` | default | 예: `bbr` |
| `apply-direct` | true | 받은 레코드를 파티션 master 노드에 직접 쓴다. false면 로컬 노드(서버가 proxy) |
| `log-level` | info | debug / info / warning / error |

### 3.2 클러스터 운영 (예: DC당 6대)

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
| 수신 | 원격 데몬 6개가 각자 이 DC의 데몬 하나에 붙는다(node-id로 분산). 받은 쓰기는 **파티션 master 노드에 직접** 적용한다. 데몬이 1초마다 `peers-clear-std`와 노드별 `replicas:max=1`로 partition map을 갱신한다. master를 모르거나 닿지 않으면 로컬 노드로 보낸다(서버가 proxy). |
| 진행 공유 | 각 데몬은 `_ce_xdr`의 공유 레코드에 노드별 bin으로 자기 LST를 1초마다 기록한다. **클러스터 LST** = 모든 현재 노드 LST의 최솟값이다. 데몬이 없는 노드가 있으면 클러스터 LST를 모르는 것으로 보고 툼스톤 회수를 멈춘다(ALARM). |
| 노드 장애 | replica가 즉시 master가 된다. 새 master의 데몬은 **넘겨받은 파티션을 클러스터 LST(죽은 노드의 마지막 기록 포함)부터 스캔해** 보낸다(handoff 복구). 죽은 노드가 보내지 못한 변경은 replica에 있으므로 빠짐없이 전송된다. 스캔이 끝날 때까지 자기 LST를 그 지점에 묶어 둔다. |
| 마이그레이션(노드 추가 등) | 파티션을 얻은 노드가 같은 handoff 복구를 한다. 파티션을 잃은 노드는 이미 기록한 변경을 계속 보낸다. 레코드가 이미 사라져 못 보낸 것은 `handoff-grace-ms` 동안 LST를 그 아래에 둬서, 새 master의 복구 지점이 그것을 덮도록 한다. |
| 툼스톤 회수(safe-LUT) | `min(이 클러스터 LST, peer 클러스터가 heartbeat로 알려준 클러스터 LST)`. 모든 노드의 데몬이 그 지점까지 보냈고 원격의 모든 노드도 그 지점까지 보냈을 때만 툼스톤을 지운다. |
| 노드 재시작 | 클러스터 epoch이 그대로라 원격은 전량 재전송을 하지 않는다. 재시작한 노드의 데몬은 클러스터의 가장 낮은 지점부터 자기 master 파티션을 복구한다. |
| 영속 노드가 옛 사본을 들고 복귀 | 클러스터 안에서도 **더 늦게 쓴 쪽이 이긴다**. XDR ns는 `conflict-resolution-policy`를 `last-update-time`으로 고정한다(설정값과 무관, 동적 변경도 거부). 순정 기본값인 `generation`이면, 노드가 빠져 있는 동안 삭제 → cemetery 회수 → 재생성된 레코드에 대해 복귀한 노드의 옛 사본(generation이 더 큼)이 migration에서 이겨 이 DC만 옛 값으로 되돌아간다(`test_node_returns_with_older_copies`). |
| 클러스터 전체 데이터 유실 | 클러스터 epoch 레코드가 사라져 새 epoch이 생긴다. 원격 데몬들이 모두 전량 재전송한다(`resync_all`). |

**운영 권장사항**:
- 데몬은 **모든 노드에** 띄운다. 빠진 노드가 있으면 그 노드가 master인 변경이 전송되지 않는다. 툼스톤도 회수되지 않는다(`CeXdrNodeNotReporting` 알림).
- `src-id`는 DC 단위다. **같은 DC의 노드는 같은 값, DC끼리는 다른 값**을 쓴다.
- **RF ≥ 2**. RF 1이면 노드가 죽을 때 아직 보내지 않은 변경도 함께 사라진다.
- **영속 스토리지 노드의 재시작 시간**: CE는 재시작이 항상 cold start라 데이터가 크면 몇 분 이상 걸린다. 노드가 `departed-safe-grace-ms`(기본 60초)보다 오래 빠져 있으면, 그 사이 삭제되고 cemetery까지 회수된 레코드는 복귀한 노드의 옛 사본으로 되살아난다(6장). 재시작에 걸리는 시간보다 넉넉하게 잡는다(그동안 cemetery는 회수되지 않고 쌓인다). 삭제된 뒤 다시 만들어진 레코드는 이 값과 무관하게 새 값이 남는다.
- **`node-id`를 고정**한다(`service { node-id ... }`). node-id가 바뀌면 이전 ID의 기록이 `departed-retain-ms`(1시간) 동안 복구 시작점을 낮게 붙잡는다. 정합성 문제는 아니고 스캔이 그만큼 커진다.
- 데몬 사이 포트 3100은 원격 DC 노드들끼리 서로 열려 있어야 한다. 메트릭 포트 9146은 Prometheus에서만, 관리 포트 3101은 운영망(기본 loopback)에서만 연다.
- 직접 적용(`apply-direct`)을 위해 각 데몬은 **같은 DC의 다른 노드 서비스 포트(3000)**에 접속할 수 있어야 한다(클라이언트가 접속하는 주소와 같다).

**클러스터 크기·namespace·용량 (CE 제한 해제)**: Community Edition의 제한은 서버 빌드의 컴파일 상수다. 서버 패치가 이를 올린다(8.1.2.5-4부터).

| 항목 | 순정 CE | 이 서버 |
|---|---|---|
| 클러스터 노드 수 (`mesh-seed-address-port` 줄 수도 같다) | 8 | 256 |
| namespace 수 | 2 | 32 |
| 노드당 저장 용량 — "unique data" = namespace마다 `장치·파일 크기 ÷ (2 × RF)`를 더한 값. 실제 데이터량이 아니라 **설정한 크기**를 기동할 때 검사한다 | 5 TiB ÷ 8 = 640 GiB (RF 2면 장치 합계 2.56 TiB) | 제한 없음 |

- **한도는 클러스터의 모든 노드가 이 릴리스가 된 뒤에 넘긴다.** 이전 릴리스나 순정 CE 노드는 9번째 노드를 무시한다(로그 `exceeding maximum supported cluster size 8`). 그 노드는 클러스터에 들어오지 못하고, 기존 8대와 데이터는 그대로다. seed 9줄 이상, namespace 3개 이상, 한도를 넘는 용량으로는 기동하지도 않는다. 이 서버의 노드는 이전 릴리스 노드와도, XDR을 켜지 않은 순정 CE 노드와도 한 클러스터에 섞이므로 넘어오는 것 자체는 롤링이다(8장. 순정 CE 8노드 클러스터를 한 대씩 바꾼 뒤 10노드로 키우는 과정을 `limits.sh --grow`가 확인한다).
- **넘긴 뒤에는 되돌릴 수 없다.** 8대를 넘는 클러스터, namespace가 3개 이상이거나 용량이 한도를 넘는 노드는 이전 릴리스나 순정 CE로 돌릴 수 없다.
- **CE에 없는 기능은 여전히 없다**: rack-aware, uniform balance, 압축, fast restart. 재시작은 항상 장치 전체를 읽는 cold start이므로 노드에 데이터를 많이 둘수록 재시작이 길어진다(위 "영속 스토리지 노드의 재시작 시간").
- **메모리**: 노드당 40~65MB를 더 쓴다(측정: namespace 1개에서 서버 힙 +39MB, 2개에서 상주 메모리 +64MB. 파티션별 테이블이 256노드 크기가 된다).
- **데몬 하나는 namespace 하나를 복제한다.** 설정의 `namespace`가 그것이고, 나머지 namespace는 DC 사이를 건너가지 않는다(10노드 베드에서 확인). 한 노드에서 여러 namespace를 복제하는 구성(데몬 여러 개)은 검증하지 않았다.
- 검증한 범위는 10 + 10노드, namespace 3개, 노드당 설정 용량 4 TiB까지다(4장, 6장).

### 3.3 WAN·보안 (바다 건너 IDC 간)

데몬 사이 링크는 인터넷이나 해저 케이블 구간을 지나는 것을 전제로 한다.

**보안**

**기본은 사전 공유 키(PSK)다.** DC 쌍마다 32바이트 키 하나를 양쪽 설정에 두면 끝이다. CA·인증서 발급·만료 관리가 필요 없다. 실행 비용은 인증서 방식과 같다(인증은 연결할 때 한 번이고, 데이터 암호화는 같은 AES-GCM이다).

```bash
aerospike-ce-xdr --gen-key > /etc/aerospike-ce-xdr/dc1-dc2.key    # 한 번 만들어 두 DC의 모든 노드에 같은 파일
chown root:aerospike-ce-xdr /etc/aerospike-ce-xdr/dc1-dc2.key && chmod 640 /etc/aerospike-ce-xdr/dc1-dc2.key
```
```
# dc1 노드들                                            # dc2 노드들
peer     dc2 dc2-n1:3100,dc2-n2:3100                    peer     dc1 dc1-n1:3100,dc1-n2:3100
peer-key dc2 /etc/aerospike-ce-xdr/dc1-dc2.key          peer-key dc1 /etc/aerospike-ce-xdr/dc1-dc2.key
```

| 위협 | 대응 |
|---|---|
| 도청, 변조 | **TLS 1.3**(PSK + ECDHE, AES-128-GCM 또는 ChaCha20-Poly1305). 키가 나중에 새어도 지난 트래픽은 풀 수 없다(ECDHE). 압축·재협상·세션 티켓은 끈다. |
| 가짜 DC, 중간자 | 키를 가진 쪽만 핸드셰이크를 마칠 수 있다(양방향). 받는 쪽은 연결을 인증한 키의 DC와 HELLO에서 주장한 DC가 같아야 받는다. 키는 DC 쌍마다 따로라서 다른 쌍의 키로는 사칭할 수 없다. |
| 설정에 없는 DC | `peer`에 없는 DC의 HELLO는 거부한다. |
| 스캔, 무차별 접속 | IP 대역 제한은 **서버 방화벽**(nftables/iptables, 클라우드 보안 그룹)에서 3100번을 원격 DC 노드 주소로만 연다. 데몬의 `peer-allow`는 선택 사항이다. 키가 없는 접속은 핸드셰이크에서 끊기고 `inbound_rejected_total{reason="tls"}`로 센다(`CeXdrConnectionsRejected` 알림). |
| 관리 명령 노출 | STATS/PAUSE는 `admin-listen`(기본 127.0.0.1:3101)으로만 받는다. TLS를 켜면 peer 포트는 관리 요청을 거부한다. |
| 평문 운영 실수 | 링크가 평문이면 기동 로그에 `PLAINTEXT`로 남고, `peer_link_tls 0`이 되며 `CeXdrPeerLinkInsecure` 알림이 뜬다. |

**키 교체(무중단)**: 새 키 파일을 만든 뒤 두 DC 모두 ① `peer-key dc2 old.key new.key`(옛 키로 접속, 둘 다 받음) → ② `peer-key dc2 new.key old.key` → ③ `peer-key dc2 new.key` 순서로 바꾸고 단계마다 데몬을 재시작한다. 각 단계에서 양쪽이 서로의 키를 받아 주므로 링크가 끊기지 않는다. 재시작 중 잠깐 끊겨도 LST부터 이어 보낸다. 키 식별자(HELLO 전에 보내는 값)는 키의 SHA-256 앞 8바이트라 키를 드러내지 않는다.

**감수할 점**: 키를 두 DC가 공유하므로, 한 DC의 키 파일이 새면 그 쌍의 양쪽을 사칭할 수 있다. 인증서 방식이라면 유출된 쪽만 사칭된다. 키 파일 권한(0640), 방화벽, 키 교체로 위험을 줄인다.

**인증서 방식(선택)**: 사내 PKI가 있으면 `tls-cert`/`tls-key`/`tls-ca`(+`tls-name`)로 mutual TLS를 쓴다. `peer-key`가 있는 peer는 키로, 없는 peer는 인증서로 붙는다. 보내는 쪽은 상대 인증서가 CA에 연결되고 그 DC 이름을 DNS SAN/CN으로 가졌는지, 받는 쪽은 HELLO의 DC 이름이 클라이언트 인증서에 있는지 확인한다. `tools/gen_certs.sh <dir> dc1 dc2`로 사설 CA와 DC별 인증서를 만들 수 있다.

**전송량 최소화**

| 단계 | 내용 |
|---|---|
| delta | 원격이 이미 가진 bin은 보내지 않는다. 원격은 (a) 클러스터 LST 아래 stamp를 모두 가졌고, (b) 이 데몬이 보내고 ack를 받은 레코드 상태도 가졌다(레코드별 ack 캐시, 클러스터 변화나 원격 데이터 유실 시 무효화). 그 위의 이 DC 출처 bin만 보낸다. 20개 bin 중 1개를 고치면 1개만 간다. |
| need-full | delta를 받았는데 그 레코드가 원격에 없으면(만료, 유실 등) 서버가 거부하고, 원격은 ack에 digest를 담아 돌려준다. 보내는 쪽은 그 레코드를 전체 상태로 다시 보낸 뒤에야 LST를 올린다. |
| 패킹 | 프로토콜 v3: varint, 배치 안에서 LUT를 앞 레코드와의 차이로, bin LUT를 레코드 LUT와의 차이로, 정수 값은 zigzag varint로 적는다. 출처가 같은 bin은 src를 생략한다. |
| 압축 | 연결 방향마다 zstd 스트림 하나(window 8MiB). 프레임마다 flush하므로 지연은 늘지 않고, 앞 배치들에 나온 set/bin 이름·값까지 사전처럼 쓴다. 128B 미만 프레임은 압축하지 않는다. |

**지연이 긴 링크(RTT 150~300ms)**

- 처리량 ≈ 창 크기 ÷ RTT다. 창은 `peer-streams × max-inflight-batches × batch-records`다. 대양 횡단 권장값은 `peer-streams 4~8`, `max-inflight-batches 128~256`이다.
- 패킷 손실이 있는 장거리 링크에서는 BBR이 CUBIC보다 훨씬 낫다. `modprobe tcp_bbr` 후 `tcp-congestion bbr`(또는 sysctl `net.ipv4.tcp_congestion_control=bbr`)를 쓴다. 커널 창 한도도 올린다: `net.core.rmem_max`/`wmem_max`=64MiB, `net.ipv4.tcp_rmem`/`tcp_wmem`의 max=64MiB.
- 스트림 하나가 끊기면 링크 전체를 다시 붙이고 LST 이후를 다시 보낸다(LWW라 중복은 무해하다). heartbeat는 모든 스트림으로 오간다. 그래서 받는 쪽이 조용한 스트림을 `peer-timeout-ms` 뒤에 끊지 않는다.

**업그레이드(v2 → v3 프로토콜)**: 받는 쪽은 v2와 v3를 모두 받는다. 보내는 쪽은 v3만 쓴다. DC를 하나씩 올리면, 먼저 올린 DC에서 아직 안 올린 DC로 가는 방향은 상대가 올라올 때까지 멈췄다가 LST부터 따라잡는다(유실 없음). TLS는 양쪽을 같이 켜야 한다. 한쪽만 켜면 그 사이 링크는 붙지 않는다.

## 4. 테스트 결과

두 베드 모두 peer 링크를 **TLS 1.3 + zstd + 스트림 2개 + delta**로 돌린다. 단일 노드 베드는 **사전 공유 키**(키 2개, 교체 경로 포함), 클러스터 베드는 **인증서** 방식이다(`config/*/aerospike-ce-xdr.conf`).

- 단일 노드 베드: `docker compose --profile test run --rm tests` 결과 **57 passed**(약 230초)다. 공통 46개와 단일 노드 베드 전용 11개를 실행하고, 클러스터 베드 전용 17개, 10노드 베드 전용 2개, 메모리 검사 1개는 건너뛴다. DC1은 `device` 파일(영속), DC2는 memory 엔진이다.
- 클러스터 베드: `docker compose -f docker-compose.cluster.yml --profile test run --rm tests` 결과 **63 passed**(약 390초, `-m "not slow"`면 약 2분)다. 공통 46개와 클러스터 베드 전용 17개를 3노드 RF 2에서 실행하고, 단일 노드 베드 전용 11개, 10노드 베드 전용 2개, 메모리 검사 1개는 건너뛴다. DC1은 memory + file(영속), DC2는 memory 엔진이다. 받은 레코드의 약 2/3가 다른 노드(master)에 직접 쓰였다(`apply_route_total`).

스위트 밖의 검증까지 `./verify.sh full`(2.1절)이 한 번에 돌린다. 아래는 8.1.2.5-4의 결과다(2026-12-08, `logs/verify/`).

| 단계 | 결과 |
|---|---|
| 정적 검사 | `VERSION` = CHANGELOG = 패치 파일 = 서버 트리, 패치가 깨끗한 CE 8.1.2.5 소스에 적용됨, 데몬 설정 키가 모두 README와 패키지 설정 예시에 있음, 테스트 77개 수집 |
| 단위 테스트(ASan + UBSan + LSan) | 전송 계층, 설정 파서 159개 검사, 코덱 퍼저 2개 시드(각각 배치 왕복 20,000회 + 변조 디코드 800,000회) 통과. `-Werror` 빌드 경고 0건 |
| CE 제한(`limits`) | 9노드, namespace 3개, 노드당 고유 데이터 1,024GiB(CE 한도 640GiB)인 클러스터가 구성되고 세 namespace 모두 읽고 쓴다. 대조: 순정 CE는 같은 설정을 seed 9줄, namespace 3개, 용량 각각으로 기동 거부. 순정 CE 8노드 클러스터(데이터 있음)를 한 대씩 이 서버로 바꾼 뒤 10노드로 늘림 — 단계마다 모든 레코드 확인. 순정 노드가 남아 있는 동안 9번째 노드는 들어오지 못하고 기존 8대는 영향 없음 |
| 단일 노드 베드 | 57 passed |
| 클러스터 베드(3 + 3) / 6노드 베드(6 + 6) | 63 passed / 63 passed |
| 10노드 베드(10 + 10, namespace 3개) | 65 passed — 스위트 전체(75초 단절, 노드 재시작, 혼돈 포함)와 `test_limits.py` |
| ASan + UBSan + LSan 데몬으로 스위트 전체(75초 단절, 혼돈 포함) | 단일 57 passed, 클러스터 63 passed. 보고 0건, 모든 데몬의 종료 코드 0(종료 시 누수 검사 통과) |
| TSan(데이터 레이스) 데몬으로 스위트 전체 | 단일 57 passed, 클러스터 63 passed. 경고 0건, 종료 코드 0 |
| 혼돈 테스트(추가 라운드) | 단일 베드 3라운드(라운드당 약 2만 연산, 장애 10~11회), 클러스터 베드 3라운드(라운드당 약 4만 연산) — 오라클 위반 0건. 위의 스위트 실행 8회에도 1라운드씩 들어 있다 |
| 메모리(6사이클, 사이클마다 새 키 1만 개 + 400KB 레코드 30개를 쓰고 지우고 회수) | 데몬 29~30MB로 일정, fd 48, 스레드 43 고정. 서버 힙은 워밍업 뒤 memory 엔진 +1MB, device 엔진 +3MB. 24사이클로 늘려도 데몬은 그대로이고 서버 힙은 6사이클쯤(memory), 15사이클쯤(device)에서 멈춘다(6장 "메모리") |
| 큰 레코드(700KB × 450) 수신 직후 데몬 상주 메모리 | 33.7MB(할당자 임계값 고정 전에는 180MB가 계속 남았다 — 6장 "메모리") |
| 롤링 업그레이드(쓰기 부하 중, 노드 하나씩) | `8.1.2.5-3` → `8.1.2.5-4`, `8.1.2.5-2` → `8.1.2.5-4`: 통과, 버전이 섞인 동안에도 DC 간 복제됨. `8.1.2.5` → `8.1.2.5-4`: 통과, 섞인 동안은 복제되지 않고 두 DC가 모두 올라온 뒤 따라잡음. 세 경우 모두 4개 구간의 오라클과 업그레이드 뒤 회귀 스위트(25 passed) 통과 |
| 데이터 파일 | 순정 CE 파일 인수, XDR 끄기·다시 켜기, 순정 CE의 기동 거부, 이전 릴리스(`8.1.2.5-2`)가 쓴 파일 읽기 — 4개 시나리오 통과 |
| 성능(`--quick`) | 최근 실행 대비 회귀 없음(steady 양방향 2만/s씩: lag p50 2.6ms, p99 20ms) |
| 패키지 | 4개 배포판 8개 패키지 빌드, 깨끗한 컨테이너 설치 테스트 통과 |

전체 75분이 걸렸다(128코어 호스트, 이미지 캐시가 있는 상태). 이 검증을 만들면서 찾아 고친 제품 결함은 하나다 — 순정 CE가 XDR ns의 데이터 파일로 기동해 옛 데이터를 내주던 문제(6장 "순정 CE로 되돌리기", 장치 표식으로 해결).

| 파일 | 검증 내용 |
|---|---|
| `test_replication.py` | 양방향 전송, 전체 타입(int/str/유니코드/float/bytes/list/map/bool/GeoJSON), user key, bin 병합, bin 삭제, increment/CDT, **핑퐁 없음**, 예약 bin 거부, 2,000건, **700KB 레코드 450건(315MiB)을 한꺼번에** |
| `test_conflicts.py` | 단절 중 서로 다른 bin 동시 수정 → 둘 다 보존, 같은 bin → 최신 값, 양쪽 동시 생성, 삭제 전파, 삭제→더 늦은 갱신 보존, 갱신→더 늦은 삭제 승리, **오래된 쓰기로 인한 부활 없음**, 재생성, replace, replace와 동시 갱신, bin 삭제 경합, TTL과 touch 전파, 만료 |
| `test_convergence.py` | 양쪽 1,500건씩 무작위 put / bin 삭제 / remove / replace를 동시에 수행(단절 포함 시나리오 포함) → 두 DC 전체 덤프가 일치 |
| `test_ttl_outage.py` | 원격 출처 레코드에 대한 touch 전파, **한쪽에서 만료되는 동안 다른 쪽이 갱신 → 전체 bin 복원**, 양쪽 만료 → 계속 없음, **TTL 단축 전파**, 단절 중 bin 갱신 vs 더 늦은 touch → 더 늦은 TTL 승리, **read-touch(읽기로 연장된 TTL) 전파** |
| `test_wan.py` | 링크가 TLS·압축·스트림 2개인지, **모든 스트림에 heartbeat**, **HELLO 전 큰 프레임 거부**, **말 없는 연결은 `peer-timeout-ms` 뒤 끊김**, **평문 접속 거부**. PSK 베드: 정상 PSK 핸드셰이크(TLSv1.3), **교체용 두 번째 키도 수락**, **틀린 키·모르는 키 식별자 거부**, **키를 다른 DC 이름으로 쓰면 거부**, 인증서 클라이언트 거부. 인증서 베드: **모르는 CA 거부**, **서버 인증서 이름 검증**, **DC1 인증서로 DC2 사칭 거부**, 설정에 없는 DC 거부, 정상 핸드셰이크. 공통: **20개 bin 중 1개를 30번 고치면 bin 30개만 전송(delta)**, **한쪽에서 만료된 레코드에 delta → need-full → 전체 복원**, 압축으로 바이트 3배 이상 절감, partition map 4096, (클러스터) **master 직접 적용** |
| `test_zz_faults.py` | safe-LUT 이후 tomb raider 회수(양쪽), **데몬 중지 중 500건 쓰기와 삭제 → checkpoint 기반 복구**, **전송 중인 데몬을 멈춰도 종료 코드 0(스레드 정리) → 재시작 후 따라잡음**, **DC1 서버 cold start(파일 스토리지) → 레코드·XDR 상태·cemetery 복원, 양방향 쓰기 정상, 전량 재전송 없음**, **DC2 서버 재시작(데이터 유실) → DC1이 DC2 출처 bin까지 포함해 전량 복원** |
| `test_zz_cluster.py` (클러스터) | **영속 노드가 빠져 있는 동안 삭제 → 복귀해도 모든 사본에서 삭제 유지, 회수 후에도 부활 없음(slow)**, **영속 노드가 삭제·회수·재생성 사이에 빠졌다가 옛 사본을 들고 복귀 → 모든 사본이 새 값(slow)**, 노드별 master 합계 4096, **RF 2에서도 레코드당 한 번만 전송**(모든 노드가 자기 몫을 보냄), **노드 하나가 멈추면 모든 노드의 safe-LUT가 그 노드의 진행 아래에 머묾**(툼스톤 보존) → 재개 후 진행, **master 노드가 아직 보내지 않은 변경을 가진 채 죽음 → replica들이 넘겨받아 전송(handoff 복구, 스캔 이어받기 포함)**, 원격 노드 재시작은 전량 재전송이 아님(클러스터 epoch 유지), 부하 중 노드 재시작 후 두 DC 일치, **"클러스터 안정" 대기 조건(`cluster-stable`)이 복귀한 노드가 다 채워지기 전에는 열리지 않는지**(테스트와 업그레이드 시나리오가 다음 노드를 내리기 전에 기다리는 조건), `/metrics` 형식과 값, **Prometheus 수집과 알림 규칙 평가** |
| `test_limits.py` (10노드 베드) | **CE 제한을 넘는 클러스터**: 두 DC 모두 10노드가 한 클러스터이고 노드마다 master 파티션을 가지며(합계 4096) 그 노드의 데몬이 보내는지, **namespace 3개**를 모든 노드가 서비스하고 복제 대상이 아닌 두 namespace는 RF 2로 쓰이되 다른 DC로 건너가지 않는지 |
| `test_zz_partition.py` (slow) | **실제 75초 네트워크 단절**(iptables blackhole, 양방향): 단절 중 양쪽이 각각 약 3.3만 건의 쓰기, bin 삭제, 삭제, replace를 같은 키들에 수행한다. 감지 10초, ALARM(lag > 60초), 복구 후 **1초 안에 두 DC 완전 일치**, lag 정상화까지 확인한다. |
| `test_zzz_chaos.py` (slow), `chaos.py` | **무작위 장애 + 오라클**(2.1절): 양쪽 DC에서 쓰는 동안 데몬 일시정지·SIGKILL·재시작, 링크 차단·지연·손실, 노드 중지·강제 종료(클러스터), 서버 cold start(단일)를 시드에 따라 섞어 넣고, 걷은 뒤 모든 키를 판정한다 |
| `test_chaos_oracle.py` | 오라클이 실제로 잡는지: 몰래 되돌린 레코드, 지운 레코드의 부활, 아무도 쓰지 않은 값, 두 DC의 불일치 |
| `test_bed.py` | 베드가 **검증하려는 버전**을 돌리고 있는지(서버·데몬), XDR ns가 `last-update-time`인지, **데몬이 내는 메트릭 = README 표 = 알림 규칙 = Grafana 대시보드**(이름이 어긋나면 실패), 알림 규칙이 모두 README에 있는지 |
| `test_zzz_memory.py` (`MEM_CYCLES`) | 재접속, 쓰기, bin 삭제, replace, 큰 레코드, 삭제, tombstone 회수를 새 키로 반복하는 동안 **데몬 메모리·fd·스레드와 서버 힙이 늘지 않는지** |

pytest 밖에서 도는 검증은 다음과 같다.

| 파일 | 검증 내용 |
|---|---|
| `daemon/tests/transport_test.cc` | 전송 계층(ASan/UBSan): PSK·인증서 핸드셰이크와 거부, 프레임 한도, deadline, 압축 폭탄 |
| `daemon/tests/config_test.cc` | 설정 파서: 모든 지시어의 기본값·범위·필수 조건, 키 파일과 `peer-key`·TLS 규칙, 그리고 **패키지 설정 예시와 베드 설정 파일이 실제로 로드되는지** |
| `daemon/tests/codec_fuzz.cc` | 코덱 퍼저: 배치 왕복과 변조 디코드(시드 재현) |
| `tests/upgrade/upgrade.sh` | **롤링 업그레이드**(8장): 이전 릴리스로 베드를 띄우고(그 릴리스의 설정 파일 그대로) 쓰기 부하 중에 노드를 하나씩 이 트리로 바꾼다. 단계마다 오라클 판정, 끝나면 회귀 스위트 |
| `tests/limits/limits.sh` | **CE 제한**(3.2절): 서버 9대가 seed 9개, namespace 3개, 노드당 4 TiB 파일로 한 클러스터를 이루고 세 namespace를 읽고 쓴다. `--stock`: 순정 CE는 같은 설정을 seed·namespace·용량 각각 때문에 거부한다. `--grow`: 순정 CE 8노드 클러스터 → 9번째 노드 거부 확인 → 한 대씩 이 서버로 교체 → 10노드로 확장, 단계마다 레코드 전수 확인 |
| `tests/upgrade/storage.sh` | **데이터 파일**: 순정 CE 파일 인수(`adopt`), XDR 끄기·다시 켜기(`xdr-off`), 순정 CE가 XDR ns의 파일을 거부(`stock`), 이전 릴리스가 쓴 파일을 이 서버가 읽고 표식을 남김(`old-file`) |

## 5. 성능 테스트 (`run_performance.sh`)

`run_performance.sh`가 테스트 베드를 띄우고(필요하면 `--rebuild`), 테스트 컨테이너에서 `tools/perf.py`를 실행한다.

- **결과 저장**:
  - `perf_results/<시각>/`: `summary.md`, `summary.json`, 시나리오별 `*_timeseries.csv`(1초 간격 데몬 지표), `daemon.log`
  - `perf_results/history.csv`: 실행마다 한 줄씩 누적
- **최근 실행과 비교**: 같은 시나리오·같은 조건의 최근 8회 실행 중 **가장 나쁜 값보다** `--threshold`(기본 25%) 넘게 나빠진 핵심 지표를 `REGRESSION`으로 표시하고 exit 3으로 끝난다. 직전 1회와만 비교하면 오탐이 난다 — 최대 속도 부하(oneway)의 lag p99는 같은 빌드에서도 0.3~1.9초로 실행마다 다르다. 수렴에 실패하면 exit 1이다.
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

### 5.2 WAN 링크 개선 효과와 대양 횡단 (2026-12-07, 30초 부하, 100B 값)

같은 호스트와 같은 시나리오에서 v2 프로토콜(평문, 연결 1개, 전체 레코드 전송)과 v3(TLS 1.3 인증서 방식, zstd, 스트림 2개, delta, 파이프라인 64)를 비교했다.

| 시나리오 | 지표 | v2 (14:20 실행) | v3 |
|---|---|---|---|
| oneway (지연 없음, 최대 속도) | 최대 전송 속도 | 17.1만 rec/s | **36.8만 rec/s** |
| | lag p50 / p99 | 3,192 / 3,639 ms | **47 / 824 ms** |
| | 부하 종료 후 drain | 1.84 s | **0.81 s** |
| wan (RTT 50ms, 최대 속도) | 최대 전송 속도 | 5.2만 rec/s | **13.3만 rec/s** |
| | lag p50 / p99 | 12,905 / 14,053 ms | **4,811 / 5,905 ms** |
| | drain | 7.11 s | **2.26 s** |
| 전송 바이트(레코드당, TLS 레코드 제외) | | 측정 안 함 | **24.8 B** (압축 전 157 B, zstd 6.3배) |

**ocean** 시나리오(`--scenarios ocean`)는 대양 횡단 링크를 흉내 낸다. 방향마다 RTT 250ms, 패킷 손실 0.5%, 200Mbit/s 상한(tc netem)을 걸고 양쪽 DC가 각각 초당 5,000건을 같은 키 공간에 쓴다.

| 결과 | 값 |
|---|---|
| 수렴 | 일치(189,685건), 부하 종료 후 drain 0.97 s |
| lag DC1→DC2 p50 / p99 / max | 750 / 1,451 / 1,629 ms |
| lag DC2→DC1 p50 / p99 / max | 993 / 2,147 / 2,402 ms |
| 레코드당 전송 바이트 | 23.6 B(zstd 6.8배) |

lag에는 RTT 250ms와 `lst-margin-ms`·pull 주기 등 파이프라인 고정 지연이 들어 있다. 더 많은 쓰기를 대양 너머로 보내려면 3.3절의 `peer-streams`, `max-inflight-batches`, BBR을 쓴다.

## 6. 알려진 한계 / 다음 과제

- **카운터와 CDT의 동시 연산**은 LWW라 한쪽 결과만 남는다. 예: 양쪽에서 동시에 `increment`하면 하나는 사라진다. CRDT 카운터는 미구현이다.
- **UDF로 레코드를 삭제**하면 floor 없이 bin 단위 tombstone만 남는다. 그래서 UDF 삭제 뒤 도착한 다른 bin의 오래된 쓰기는 살아남을 수 있다.
- **batch 삭제와 내부 삭제**는 XDR ns에서 FORBIDDEN이다. 클라이언트의 단건 delete는 지원한다.
- **truncate와 eviction은 전파하지 않는다.** XDR ns에서 eviction은 기동 단계에서 거부한다.
- **검증 범위**: 2-DC다. 각 DC는 단일 노드, 3노드·6노드·10노드 클러스터(모두 RF 2)였다. 스토리지는 memory 엔진과 영속 구성(단일 노드 베드 DC1 = `device` 파일, 클러스터 베드 DC1 = memory + file)을 섞어 썼다. 6노드 베드와 10노드 베드도 같은 스위트 전체(장애, 75초 단절, 혼돈 테스트 포함)를 통과했다(4장). 3개 이상 DC(peer 여러 개)는 코드상 지원하지만 테스트하지 않았다. 모두 한 호스트의 docker 베드다 — 실제 WAN 구간, 실제 SSD 장치, 며칠 단위의 연속 운전은 여기서 검증하지 않았다(지연·손실·단절은 `tc netem`과 iptables로 모사). 서버 패치는 sanitizer 빌드로 돌려 보지 않았다(데몬만 ASan·UBSan·LSan·TSan).
- **CE 제한 해제의 검증 범위**(3.2절): 확인한 것은 10 + 10노드(XDR 스위트 전체), 9노드에 namespace 3개와 노드당 설정 용량 4 TiB(순정 CE 한도의 1.6배), 순정 CE 8노드 클러스터를 한 대씩 이 서버로 바꾼 뒤 10노드로 키우는 과정까지다. 용량은 희소 파일로 **설정 크기**만 넘겼다 — 실제로 5 TiB 넘게 채운 상태, 10노드보다 큰 클러스터, namespace 4개 이상은 돌려 보지 않았다. 상한 값(256, 32) 자체는 서버 코드가 원래 받는 범위이지만, CE 빌드 전용 코드가 그 크기에서 어떻게 동작하는지는 위 범위까지만 확인했다. 큰 클러스터로 가기 전에 같은 규모로 먼저 시험한다.
- **영속 스토리지와 삭제**: cemetery는 safe point를 지나면 회수된다. 그 뒤 노드가 cold start하면 파일에 남아 있던 예전 사본이 그 노드에서 되살아날 수 있다. cemetery 블록이 먼저 재사용된 경우이고, 순정 CE의 비영속 삭제와 같은 성질이다. 되살아난 레코드는 대개 LUT가 그 노드의 checkpoint보다 옛날 것이라 다른 DC로 다시 보내지지 않는다(이 DC에만 남는다). 노드가 내려가기 직전에 쓴 레코드는 복구 스캔에 걸려 다른 DC에도 다시 보내진다.
  - 클러스터에서는 내려가 있던 노드의 진행이 `departed-safe-grace-ms`(기본 60초) 동안 safe point를 붙잡아 cemetery를 보존한다. 영속 노드의 정비 시간이 이보다 길면 이 값을 늘리거나, 오래 내려가 있던 노드는 비워서 올린다(`cold-start-empty true` → migration이 채운다).
- **delta와 다시 만들어진 레코드**: 상대 DC에서 레코드가 만료·truncate로 사라졌다가 그쪽 쓰기로 다시 만들어지면, 우리가 보낸 delta(바뀐 bin만)는 그 새 레코드에 그대로 적용되고 예전 bin은 따라가지 않는다(EE의 `only-changed`와 같은 성질). 레코드가 아예 없으면 need-full로 전체를 다시 보낸다. 이런 패턴이 흔한 ns는 `delta-ship false`로 둔다.
- **한 레코드에 초당 1,000회 넘는 쓰기**: LUT는 ms 단위이고 쓰기마다 최소 1씩 늘어나므로(HLC) 그런 레코드의 스탬프는 시계보다 앞서 간다. 한쪽 DC에서만 뜨거운 키는 문제없다. 양쪽에서 동시에 뜨거운 키는 상대 스탬프가 60초 넘게 앞서면 로컬 쓰기가 FORBIDDEN으로 거부된다(아래 시계 항목). 7일 넘게 앞선 스탬프는 받는 쪽이 거부한다(`peer_rejected_total`).
- **통계**: ns의 `objects`에는 cemetery가 들어가지 않는다(`tombstones`에 들어간다). set별 `objects`에는 아직 포함되고, set truncate는 cemetery를 건드리지 않는다(tomb raider가 회수한다).
- **XDR 끄기**: 패치 서버에서 `conflict-resolve-writes`를 끄고 재시작하면 그 ns는 순정 CE처럼 동작한다. 파일에 남아 있던 cemetery는 cold start가 끝날 때 버린다(그동안 옛 사본을 가리는 역할만 한다). 다시 켜면 꺼져 있는 동안 쓴 레코드도 상대 DC로 간다(`tests/upgrade/storage.sh xdr-off`로 확인).
- **순정 CE로 되돌리기**: 순정 CE 바이너리는 XDR ns가 쓰던 device/file의 레코드(bin 메타, cemetery)를 읽지 못한다. 그래서 패치 서버는 XDR ns의 장치 헤더에 표식을 남기고, 순정 CE는 그 장치에서 `device has 'single-bin' data but 'single-bin' is no longer supported`로 **기동을 거부한다**(`storage.sh stock`으로 확인). 표식이 없으면 순정 CE가 읽지 못하는 레코드를 건너뛰고 기동해, 파일에 남은 옛 사본과 지운 레코드를 정상 데이터처럼 내준다.
  - 가장 쉬운 되돌림은 패치 서버를 그대로 두고 XDR만 끄는 것이다(위 항목).
  - 바이너리까지 순정으로 바꾸려면 데이터를 클라이언트 경로로 옮긴다: asbackup → 장치를 비움 → 순정 CE 기동 → asrestore. 이 경로는 여기서 테스트하지 않았다. XDR 레코드를 가진 노드와 순정 노드를 한 클러스터에 섞을 수 없다(migration으로 넘어간 레코드도 순정이 읽지 못한다).
  - 반대 방향(순정 CE가 쓰던 파일 위에 패치 서버 + XDR)은 그대로 된다. 있던 레코드가 모두 남고 첫 동기화로 상대 DC에 간다(`storage.sh adopt`로 확인).
- **클러스터 내부 split brain**: 소수 쪽 노드가 epoch 레코드를 읽지 못해 새로 만들면, 합쳐진 뒤 상대 DC가 전량 재전송을 한 번 한다(데이터는 LWW라 안전하고, 대역폭만 든다).
- **메모리**: 데몬은 스트림마다 zstd 문맥을 둔다(보내는 스트림당 약 9MB, 받는 연결당 약 8MB). peer마다 delta용 ack 캐시가 약 10MB다. `peer-streams`와 원격 노드 수를 크게 잡으면 그만큼 는다.
  - 큰 레코드를 한꺼번에 받으면 처리 중인 배치만큼 잠시 늘었다가 돌아온다. glibc는 큰 버퍼를 한 번 해제하면 mmap·trim 임계값을 그 크기까지 올려(최대 32·64MiB) 스레드별 arena가 그만큼을 계속 쥐고 있는데, 데몬은 기동할 때 두 임계값을 128KiB로 고정하고 60초마다 `malloc_trim`을 부른다.
  - 서버: `storage-engine device`는 최근 쓴 블록을 post-write 캐시(기본 256MiB)에 두므로 쓰기가 이어지면 힙이 그 상한까지 는다. 순정 CE 동작이고 XDR 패치와 무관하다.
  - 서버: 연결이 맺어졌다 끊어지기를 반복하면 힙(`heap_allocated_kbytes`)이 한동안 조금씩 늘다가 멈춘다. 서비스 스레드마다(device ns가 있으면 CPU당 5개) 할당자 캐시가 차는 것으로, 이것도 순정 CE 동작이다. XDR이 없는 순정 CE 8.1.2.5에 같은 쓰기·삭제를 주면 연결 하나로는 24사이클 내내 평탄하고(1,230MB), 200연산마다 연결을 바꾸면 24사이클에 58MB 늘면서 둔화한다(마지막 8사이클은 +1MB). XDR 베드의 메모리 검사(4장)에서는 device 엔진 서버가 15사이클쯤(+12MB), memory 엔진 서버가 6사이클쯤(+1MB)에서 멈췄다.
- **Strong Consistency 모드**는 대상이 아니다(AP 네임스페이스 전제).
- **링(기본 4M 엔트리, 메모리)**: overflow나 재시작 시 LST 기반 SCAN으로 메운다.
  - SCAN 응답은 파티션당 20만 건이 상한이다. 넘는 파티션은 마지막 digest부터 이어서 스캔하므로 파티션 크기에 제한은 없다.
  - SCAN은 레코드 LUT로 거르므로 ns 인덱스 전체를 훑는다. 수억 건 규모에서는 catch-up 스캔 비용을 따로 검증해야 한다.
  - SCAN 요청은 서버의 service 스레드에서 그대로 돈다. 응답 하나는 digest 40만 건에서 끊기고 나머지 파티션은 데몬이 다시 요청하지만, 파티션이 아주 크면 `scan-pids-per-request`를 줄여 한 요청이 스레드를 잡는 시간을 줄인다.
- **WAN 전송 상한**: 창 크기(`peer-streams × max-inflight-batches × batch-records`) ÷ RTT를 넘지 못한다. 대양 횡단은 3.3절 권장값을 쓴다.
- **delta의 전제**: 각 DC는 자기 출처 bin을 다른 모든 DC에 직접 보낸다(full mesh). A→B→C처럼 중계하는 구성은 지원하지 않는다.
- **키·인증서 폐기**: 새어 나간 키는 위의 교체 절차로 바꾼다. 인증서 방식의 CRL/OCSP는 확인하지 않는다(CA를 바꾼다).
- **시계**: DC 간 시계 오차가 크면 "최신"의 정의가 그만큼 흔들린다.
  - 로컬 쓰기는 **다른 DC가 찍은** bin 스탬프가 현재 시각보다 60초 넘게 앞서 있으면 거부된다(skew 상한). 자기 DC가 찍은 스탬프는 따지지 않는다(뜨거운 키에서 HLC가 앞서 가는 것은 정상).
  - XDR로 들어온 쓰기는 스탬프가 받는 쪽 시계보다 7일 넘게 앞서 있으면 거부된다(고장 난 시계가 레코드를 영구히 "최신"으로 만드는 것을 막는다).
  - NTP 동기화가 전제다.

## 7. 모니터링 (Prometheus)

모든 데몬이 `http://<node>:9146/metrics`(`metrics-listen`)에서 Prometheus 텍스트 포맷을 낸다. 모든 시계열에는 `dc`, `namespace`, `node`(node-id) 라벨이 붙고, 원격 DC별 시계열에는 `peer` 라벨이 더 붙는다. 다음 파일을 함께 제공한다.

| 파일 | 내용 |
|---|---|
| `monitoring/prometheus.yml` | scrape 설정 예시. DC마다 모든 노드를 대상으로 적는다(6대 × 2 DC = 12 대상). |
| `monitoring/alerts.yml` | 알림 규칙 15개. `promtool check rules`로 검증했다. |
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
| `inbound_records_total{result=applied\|lost_conflict\|rejected\|retry\|abandoned}` | counter | 수신 결과. `lost_conflict`는 로컬이 더 최신이었다는 뜻으로 정상이다. `abandoned`는 연결이 끊겨 적용하지 않고 버린 레코드다(보낸 쪽이 다시 보낸다). |
| `peer_recoveries_total{kind=lst\|handoff}`, `peer_scan_catchups_total`, `peer_ring_gaps_total` | counter | 복구 경로가 동작한 횟수 |
| `peer_errors_total`, `peer_rejected_total` | counter | 링크·전송 실패, 원격이 영구 거부한 레코드 |
| `peer_read_errors_total` | counter | 로컬 노드가 읽지 못해(스토리지 오류) 보내지 못한 레코드. 0이어야 한다. 해당 digest는 데몬 로그에 남는다 |
| `peer_ring_backlog{peer}`, `ring_overwritten_total` | gauge / counter | 링에 밀린 양, 덮어쓴 양 |
| `peer_full_resync{peer}`, `paused`, `up`, `uptime_seconds`, `build_info{version}` | gauge | 상태, 데몬 버전(`aerospike-ce-xdr --version`, `--stats`의 `version`) |
| `peer_bytes_total{peer,dir=out\|in,kind=wire\|raw}`, `peer_compression_ratio{peer}` | counter / gauge | 링크 바이트(wire = 실제 전송, raw = 압축 전), 압축률 |
| `peer_delta_records_total`, `peer_need_full_total` | counter | delta로 보낸 레코드, 원격에 없어 전체로 다시 보낸 레코드 |
| `peer_streams`, `peer_link_tls`, `peer_link_compressed`, `tls_enabled` | gauge | 연결된 스트림 수, 링크의 TLS·압축 여부 |
| `apply_route_total{route=direct\|local}`, `apply_direct_fallbacks_total`, `router_mapped_partitions` | counter / gauge | 받은 레코드를 master에 직접 쓴 수와 로컬 노드로 보낸 수, master를 아는 파티션 수(4096이어야 함) |
| `inbound_rejected_total{reason=peer_allow\|tls\|hello\|limit}`, `inbound_need_full_total`, `inbound_bytes_total{kind}` | counter | 거부한 연결(`limit` = `max-connections` 초과), need-full로 돌려준 레코드, 수신 바이트 |
| `inbound_max_idle_seconds` | gauge | 받는 peer 연결 가운데 가장 오래 조용한 연결의 침묵 시간. heartbeat가 모든 스트림에 가므로 `heartbeat-ms` 근처여야 한다 |
| `inbound_connections`, `inbound_batches_total`, `apply_queue_batches` | gauge / counter / gauge | 받는 peer 연결 수, 적용한 배치 수, apply pool에서 기다리는 배치 수 |
| `peer_connects_total`, `peer_recovering{peer}`, `peer_handoff_skips_total` | counter / gauge / counter | 접속 성공 횟수, 복구·handoff 스캔 중이면 1, 파티션의 새 master에게 넘긴 변경 수 |
| `ring_writes_total`, `partitions_gained_total`, `cluster_changes_total`, `src_id` | counter / gauge | 이 노드 링에 기록된 변경 수, 넘겨받은 파티션 수, 클러스터 키 변경 횟수, 이 DC의 src-id |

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
| `CeXdrPeerLinkInsecure` | 링크가 TLS 없이 10분 |
| `CeXdrConnectionsRejected` | 10분에 거부한 peer 연결 > 5 (설정 오류나 탐색) |
| `CeXdrRecordsRejected` | 원격이 레코드를 거부 |
| `CeXdrReadErrors` | 로컬 노드가 읽지 못해 보내지 못한 레코드가 있음 |
| `CeXdrShipErrors` | 전송 실패가 계속됨 |
| `CeXdrInboundRetries` | 수신 적용이 계속 재시도됨 |
| `CeXdrFullResync` | 원격 클러스터 데이터 유실로 전량 재전송 중 |
| `CeXdrPaused` | 관리자 일시정지 10분 |

서버 자체 지표(메모리, stop-writes, 네임스페이스 통계)는 공식 **aerospike-prometheus-exporter**(CE에서도 동작, 기본 포트 9145)로 함께 수집한다. 장시간 단절 중에는 `tombstones`와 서버의 메모리 사용률을 같이 봐야 한다(5.1절).

## 8. 패키지와 릴리스

서버(패치 적용)와 데몬을 배포판별 설치 패키지로 만든다. **버전은 하나뿐이다.** 기반 CE 서버 버전이 곧 릴리스 버전이다.

| 파일 | 내용 |
|---|---|
| `VERSION` | 고정한 CE 버전 = 릴리스 버전 = 패키지·데몬 버전 (현재 `8.1.2.5-4`, 태그 `v8.1.2.5-4`). 같은 서버 버전에서 XDR만 고쳐 다시 낼 때는 `8.1.2.5-4`처럼 패키지 리비전을 붙인다(없으면 1). |
| `packaging/server.commit` | 그 버전을 빌드할 upstream 커밋(`36bd2daa`, "Publish CE v8.1.2.5 to master") |

- **최신 CE 확인.** `packaging/update_server.sh`가 upstream `master`의 "Publish CE vX to master" 커밋에서 최신 공개 CE를 찾는다. `--apply`를 주면 `VERSION`과 `server.commit`을 그 버전으로 고정한다. 그다음 `patches/ce-xdr.patch`를 새 버전에 맞추고 `./verify.sh full`을 통과시킨다(2.1절: 패치가 깨끗한 소스에 적용되는지, 두 베드의 스위트, sanitizer, 혼돈 테스트, 이전 릴리스에서의 롤링 업그레이드, 순정 CE 파일 인수, 성능, 패키지까지 한 번에 본다).
- **8.2.0.0을 쓰지 않는 이유.** upstream에는 `v8.2.0.0` 태그도 있지만, 그 태그의 jemalloc submodule 커밋이 공개 저장소에 없어 빌드할 수 없다. bare 태그 `8.2.0.0`도 8.1.2.5 커밋을 가리키는 다음 릴리스 표시일 뿐이다. 그래서 현재 공개된 최신 CE는 8.1.2.5다(2026-12-07 확인).

| 패키지 | 내용 | 버전 (deb / rpm) |
|---|---|---|
| `aerospike-ce-xdr-server` | 패치된 `asd`와 upstream과 같은 파일 구성(`aerospike.service`, `/etc/aerospike/aerospike.conf`, `/opt/aerospike/...`, `aerospike` 사용자 생성). 예시 `/etc/aerospike/sample/aerospike_ce_xdr.conf`, `/opt/aerospike/doc/ce-xdr.patch` 추가. `aerospike-server-community`를 대체(Provides/Conflicts/Replaces) | `8.1.2.5-4` / `8.1.2.5-4.el9` |
| `aerospike-ce-xdr` | `/usr/bin/aerospike-ce-xdr`, `aerospike-ce-xdr.service`(DynamicUser, 자동 enable 안 함), conffile `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf`(필수 3줄을 채우기 전에는 기동 거부), `/usr/share/doc/aerospike-ce-xdr/monitoring/` | `8.1.2.5-4` / `8.1.2.5-4.el9` |

- `asd --version`과 `asinfo -v build`는 upstream과 똑같이 `8.1.2.5`를 돌려준다(도구 호환, 빌드 SHA는 upstream 커밋).
- `aerospike-ce-xdr --version`과 메트릭 `build_info{version}`은 패키지 버전 `8.1.2.5-4`를 보여준다.
- 패키지 이름이 달라서 stock 저장소의 `apt upgrade`/`dnf upgrade`가 패치 서버를 조용히 덮어쓰지 못한다.
- XDR을 켜지 않은 namespace(`conflict-resolve-writes` 없음)는 stock CE와 똑같이 동작한다.
- 빌드 텔레메트리(`AEROSPIKE_TELEMETRY`)는 끈다.

```bash
packaging/build_packages.sh                 # ubuntu24.04 (기본)
packaging/build_packages.sh all             # ubuntu22.04 ubuntu24.04 debian12 el9
packaging/smoke_test.sh all                 # 깨끗한 컨테이너에 설치 → 버전 확인 → asd(XDR ns) + 데몬 기동 → /metrics 확인
# 결과: dist/8.1.2.5-4/aerospike-ce-xdr-server-8.1.2.5-4-ubuntu24.04-amd64.deb,
#       dist/8.1.2.5-4/aerospike-ce-xdr-8.1.2.5-4-ubuntu24.04-amd64.deb, ..., SHA256SUMS
```

- 서버는 항상 고정 커밋의 깨끗한 checkout(`temps/pkg-src/`, 최초 1회)에 `patches/ce-xdr.patch`를 적용해 빌드한다. 개발용 `temps/aerospike-server`는 쓰지 않는다.
- 각 배포판 컨테이너 안에서 빌드하므로 의존성(`Depends`/`Requires`)은 그 배포판 기준으로 계산된다.

**릴리스.** 먼저 `./verify.sh full`을 통과시킨다(2.1절). push와 PR마다 `.github/workflows/ci.yml`이 `./verify.sh quick`을 돌리고, Actions 화면에서 수동 실행하면 다른 레벨도 돌릴 수 있다. 태그 `v<VERSION>`을 push하면 `.github/workflows/release.yml`이 실행된다. 4개 배포판을 빌드하고 smoke test를 거친 뒤 GitHub Release에 패키지, `SHA256SUMS`, 설치 안내(`packaging/release_notes.sh`)를 올린다. 태그가 `VERSION`과 다르면 실패한다. Actions 화면에서 수동 실행하면 Release 없이 artifact만 만든다.

```bash
git tag v8.1.2.5 && git push origin master v8.1.2.5
# XDR 수정만 다시 낼 때: echo 8.1.2.5-4 > VERSION; git commit -am "8.1.2.5-4"; git tag v8.1.2.5-4; git push origin master v8.1.2.5-4
```

**설치(양쪽 DC의 모든 노드).**

```bash
sudo apt install ./aerospike-ce-xdr-server-8.1.2.5-4-ubuntu24.04-amd64.deb ./aerospike-ce-xdr-8.1.2.5-4-ubuntu24.04-amd64.deb
# el9: sudo dnf install ./aerospike-ce-xdr-server-8.1.2.5-4-el9.x86_64.rpm ./aerospike-ce-xdr-8.1.2.5-4-el9.x86_64.rpm
```

1. `/etc/aerospike/aerospike.conf`: `xdr { src-id N }`(DC 안에서는 같게, DC마다 다르게)와 복제할 namespace에 `conflict-resolve-writes true`를 넣고 `systemctl restart aerospike`. 링 크기 등 서버 환경 변수는 `/etc/sysconfig/aerospike`에 넣는다.
2. `/etc/aerospike-ce-xdr/aerospike-ce-xdr.conf`: `dc-name`, `namespace`, `peer <원격 DC> host:3100,...`, 그리고 링크 키 `peer-key <원격 DC> <키파일>`(3.3절. 키나 인증서가 없으면 링크는 평문이다).
3. `systemctl enable --now aerospike-ce-xdr`. DC 사이에 TCP 3100을 열고, 외부 Prometheus가 각 노드의 :9146/metrics를 수집(pull)하게 한다(7장).

stock CE 8.1.2.5 노드에 설치하면 deb는 그 자리에서 교체된다(`aerospike-server-community` 제거, 데이터와 conffile 유지). el9에서는 `dnf swap aerospike-server-community ./aerospike-ce-xdr-server-...rpm`을 쓴다. 순정 CE가 쓰던 데이터 파일은 그대로 이어받는다. 반대로 XDR ns가 쓰던 파일은 순정 CE가 열지 못한다(6장 "순정 CE로 되돌리기").

**설정 확인.** 데몬 설정을 고쳤으면 재시작하기 전에 확인한다. 설정 문법, 값의 범위, 키·인증서 파일까지 읽어 보고 문제가 있으면 이유를 내고 종료 코드 2로 끝난다.

```bash
aerospike-ce-xdr --check-config /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf
# /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf: ok (dc-name dc1, namespace test, 1 peer, link pre-shared key)
```

**업그레이드(이전 릴리스 → 이 릴리스).** 노드 하나씩, 쓰기를 받는 채로 한다. 설정 파일은 그대로 쓴다.

```bash
systemctl stop aerospike-ce-xdr                                   # 1) 데몬 정지
apt install ./aerospike-ce-xdr-server-*.deb ./aerospike-ce-xdr-*.deb   # 2) 두 패키지 설치
systemctl restart aerospike && systemctl start aerospike-ce-xdr   # 3) 서버, 데몬 기동
asinfo -v 'cluster-stable:size=<노드 수>;ignore-migrations=false'  # 4) 모든 노드가 같은 클러스터 키를 답할 때까지 기다린 뒤 다음 노드
```

- **4)를 건너뛰면 데이터를 잃는다.** memory 엔진 노드는 비어서 돌아오고 migration이 다시 채운다. RF 2에서 그 전에 다음 노드를 내리면 두 사본이 모두 사라진 파티션이 생기고, 다른 DC가 이미 보낸 레코드는 다시 오지 않는다(순정 Aerospike의 롤링 재시작과 같은 규칙이다). 답이 `ERROR:...:unstable cluster`인 동안은 기다린다.
- `tests/upgrade/upgrade.sh`가 이 절차를 양쪽 DC에서 쓰기 부하를 건 채로 돌리고, 단계마다 오라클(2.1절)로 유실·되돌아감·부활이 없는지 본다.

| 출발 버전 | 절차 | 버전이 섞인 동안의 DC 간 링크 |
|---|---|---|
| `8.1.2.5-3` | 롤링, DC 하나씩 해도 된다. 바뀌는 것은 서버의 제한뿐이고, 두 릴리스의 노드는 한 클러스터에 섞인다. **8대·namespace 2개·용량 한도는 클러스터의 모든 노드를 올린 뒤에 넘긴다**(3.2절) | **복제된다**(데몬과 프로토콜이 같다) |
| `8.1.2.5-2` | 롤링, DC 하나씩 해도 된다 | **복제된다**(프로토콜 v3 그대로, 양방향 확인) |
| `8.1.2.5` | DC 안에서는 롤링. 두 DC를 짧은 간격으로 올린다 | **복제되지 않는다**(프로토콜 v2 ↔ v3, 링크 보안 없음). 잃는 것은 없다 — 양쪽이 변경을 쥐고 있다가 두 DC가 모두 올라온 뒤 따라잡는다(오라클로 확인). 그동안 lag 알림이 뜬다. 관리 포트가 `admin-listen`(127.0.0.1:3101)으로 분리된 것도 이때 바뀐다 |

영속 스토리지 노드는 재시작이 cold start이므로 `departed-safe-grace-ms`를 재시작에 걸리는 시간보다 길게 둔다(6장 "영속 스토리지와 삭제").

### 변경 이력

자세한 내용은 [CHANGELOG.md](CHANGELOG.md)에 있다(릴리스 노트에 해당 버전 항목이 들어간다).

| 버전 | 내용 |
|---|---|
| `8.1.2.5-4` | **CE 제한 해제**: 클러스터 노드 8 → 256대, namespace 2 → 32개, 노드당 저장 용량 제한(5 TiB ÷ 8) 없음(3.2절). 데몬은 8.1.2.5-3과 같다. 검증에 `limits` 단계(9노드, namespace 3개, 노드당 4 TiB, 순정 CE 대조)와 10 + 10노드 베드(`cluster10`)를 더했다. |
| `8.1.2.5-3` | 안정화. **영속 스토리지 지원**(cold start에서 XDR 상태 복원), **영속 노드가 옛 사본을 들고 복귀할 때 값이 되돌아가던 문제 수정**(XDR ns는 `last-update-time` 고정), 큰 레코드에서 전송이 멈추던 문제 수정, read-touch 전파, 모든 스트림에 heartbeat, 읽지 못하는 레코드 건너뛰기와 알림, 깨끗한 종료, 인증 전 연결 제한(`max-connections`), 큰 레코드 수신 뒤 데몬 메모리가 돌아오지 않던 문제 수정. sanitizer·퍼저·메모리 검증(4장). **순정 CE가 XDR ns의 데이터 파일로 기동해 옛 데이터를 내주던 문제 수정**(장치 표식 → 기동 거부). 검증 체계 추가: `verify.sh`(혼돈 테스트 + 오라클, sanitizer 스위트, 롤링 업그레이드, 데이터 파일 호환, 6노드 베드), `--check-config`. |
| `8.1.2.5-2` | WAN 링크: TLS 1.3 사전 공유 키(인증서 선택), 프로토콜 v3, delta 전송, zstd, 다중 스트림, 파티션 master 직접 적용. 패키지로 릴리스하지는 않았다. |
| `8.1.2.5` | 첫 릴리스: 서버 패치(bin 단위 LWW, 삭제 전파, 변경 링), 데몬, 클러스터, Prometheus 메트릭, deb/rpm 패키지. |
