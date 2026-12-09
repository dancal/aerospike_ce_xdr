# aerospike-ce-xdr 설계서 (구현 기준)

[English](DESIGN.md) | **한국어**

이 문서는 **지금 구현되어 있는 설계**를 설명한다. 대상 버전은 `VERSION` 8.1.2.5-4(CE 8.1.2.5, 패키지 리비전 4)다.

- 조사 결과와 원래 개발 계획은 [`reports/에어로스파이크 엔터프라이즈 XDR 기능 분석.md`](../reports/에어로스파이크%20엔터프라이즈%20XDR%20기능%20분석.md)에 있다. 계획과 구현이 다른 점은 그 보고서의 Part D와 이 문서 13장에 정리했다.
- 빌드, 테스트, 운영, 성능은 [README](../README.ko.md)에서 다룬다.

## 목차

1. 목표와 범위
2. 전체 구성
3. 데이터 모델
4. 병합 규칙
5. 서버 패치
6. 서버 ↔ 데몬 제어 프로토콜
7. 데몬 구조와 전송 경로
8. 데몬 ↔ 데몬 프로토콜과 WAN 전송
9. 클러스터
10. 삭제와 tombstone 회수
11. 장애 처리
12. 배포, 패키지, 버전
13. 설계 결정 기록

---

## 1. 목표와 범위

| 항목 | 결정 |
|---|---|
| 방향 | **양방향(active-active)**. 2개 DC를 검증했다. 프로토콜과 peer 설정은 N개 DC mesh를 가정한다. |
| 에디션 | 양쪽 모두 **Aerospike CE**(8.1.2.5) + `patches/ce-xdr.patch` |
| 충돌 해결 | **bin 단위 LWW**. 전역 버전은 (LUT, src-id)다. 동시 수정이 서로 다른 bin이면 둘 다 남고, 같은 bin이면 더 최신 값이 남는다. |
| 삭제 | **가능한 한 보장**한다. 모든 삭제를 tombstone(delete floor)으로 남기고, 양쪽 DC가 모두 반영한 것이 확인된 뒤에만 회수한다. |
| 구조 | 서버에는 최소 패치만 넣고, 전송은 노드마다 붙는 **별도 데몬 `aerospike-ce-xdr`(C++17, 의존성은 OpenSSL과 zstd뿐)**이 맡는다. |
| 클러스터 | DC당 N대 클러스터를 지원한다. 노드마다 데몬 1개를 두고, 각 데몬은 자기 노드가 master인 변경만 보낸다. |
| CE 제한 | 서버 패치가 CE 빌드의 제한을 올린다: 클러스터 256노드(CE 8), namespace 32개(CE 2), 노드당 저장 용량 제한 없음(CE 5 TiB ÷ 8). 그 밖의 EE 기능(rack-aware, fast restart, 압축 등)은 대상이 아니다. |
| 범위 밖 | Strong Consistency 모드, truncate와 eviction 전파, 카운터와 CDT의 동시 연산 병합(CRDT) |

## 2. 전체 구성

### 2.1 배치

```
 DC1 (src-id 1)                                                   DC2 (src-id 2)
┌─────────────────────────────────────────┐                     ┌─────────────────────────────────────────┐
│ node n1                                 │                     │ node m1                                 │
│  ┌───────────────┐ loopback ┌─────────┐ │ TLS+zstd :3100 ×N   │ ┌─────────┐ loopback ┌───────────────┐  │
│  │ asd (patched) │◀────────▶│ ce-xdr  │◀┼─────────────────────┼▶│ ce-xdr  │◀────────▶│ asd (patched) │  │
│  └───────────────┘  :3000   └────┬────┘ │  BATCH / ACK / HB   │ └────┬────┘  :3000   └───────────────┘  │
│ node n2   (same)                 │:9146 │                     │      │:9146   node m2   (same)          │
│ node n3   (same)                 │      │                     │      │        node m3   (same)          │
│    ▲ fabric / heartbeat (stock)  │      │                     │      │                                  │
└────┼─────────────────────────────┼──────┘                     └──────┼──────────────────────────────────┘
     │ replica writes, migrations  │ /metrics (pull)                   │ /metrics (pull)
                                   ▼                                   ▼
                            ┌──────────────────────── Prometheus ─────────────────────────┐
                            │ scrape every node :9146 · alerts.yml · Grafana dashboard    │
                            └─────────────────────────────────────────────────────────────┘
```

- **노드마다** 패치된 `asd`와 `aerospike-ce-xdr`를 함께 둔다. 데몬은 자기 노드에 loopback(127.0.0.1:3000)으로만 붙는다. 서버가 제어 명령을 loopback에서만 받기 때문이다.
- 각 데몬은 `peer` 목록에 있는 원격 DC 데몬 **하나**에 `peer-streams`개 연결(스트림)로 붙는다. 시작 위치는 `node_id % n`이고, 실패하면 목록의 다음 주소로 넘어간다. 원격 DC의 데몬들이 이 DC의 데몬들에 고르게 나뉘어 붙는다.
- 받은 레코드는 그 레코드의 **파티션 master 노드에 직접** 쓴다(router, 8.7절). 그래서 데몬은 같은 DC 다른 노드의 서비스 포트(3000)에도 접속한다. 제어 명령(type 5)만 loopback 전용이고 XDR write는 어느 노드에서나 받는다.
- 서버만 설치하면 변경을 **기록만** 하고 보내지는 않는다. 복제가 일어나려면 데몬이 꼭 있어야 한다.
- Prometheus가 각 데몬의 `:9146/metrics`를 수집(pull)한다. 데몬이 메트릭을 push하지는 않는다.

### 2.2 노드 내부

```
┌──────────────────────── asd (patched CE) ────────────────────────┐
│ client write ─▶ rw_utils_ce: HLC stamp · bin LWW · tombstones    │
│                     │ (master only)                              │
│                     ▼                                            │
│        change ring per XDR ns (digest, lut) ── 4M entries        │
│ tomb raider ◀── safe-LUT       type-5 control (loopback only):   │
│ (drops cemeteries < safe)      PULL READ_META SCAN SET_SAFE_LUT  │
│                                STATUS CLUSTER                    │
│ XDR write (INFO1_XDR + per-op stamp + field 251) ─▶ merge        │
└───────────────────────────────▲──────────────────▲───────────────┘
                     PULL/READ_META/SCAN/...       │ XDR write (apply pool)
┌───────────────────────────────┴──────────────────┴───────────────┐
│ aerospike-ce-xdr                                                 │
│  shipper (1 per peer)   ring → dedupe → READ_META → delta → BATCH┼─▶ peer
│                         recovery / scan catch-up / handoff scan  │  (TLS, zstd,
│  receiver               HELLO · BATCH · HEARTBEAT ◀──────────────┼── N streams)
│   └ apply pool          workers → partition master (router)      │
│  router (1 s)           peers-clear-std + replicas:max=1         │
│  admin                  STATS · PAUSE on admin-listen :3101      │
│  publisher (1 s)        CLUSTER view · _ce_xdr progress records  │
│                         cluster LST · safe-LUT · epoch · alarms  │
│  metrics HTTP           GET /metrics /health                     │
└──────────────────────────────────────────────────────────────────┘
```

### 2.3 한 번의 쓰기가 복제되는 경로

```
client ──put──▶ DC1 master asd
                 1. stamp bins (lut = max(now, rec.lut+1), src = 0/local)
                 2. replicate to DC1 replicas (stock fabric)
                 3. append (digest, lut) to the change ring   ← master only
DC1 daemon ◀─PULL─ ring (every pull-interval-ms)
            4. dedupe digests, READ_META: all bins + stamps, tombstones, void-time, rec-lut
            5. keep only bins DC2 lacks (delta), BATCH ──TLS/zstd──▶ DC2 daemon
               (round-robin over streams, up to max-inflight-batches unacked)
DC2 daemon  6. XDR write to the partition's master asd (router; local node as fallback)
DC2 asd     7. per bin: apply only if incoming stamp > current (else LOST_CONFLICT)
            8. not put in the ring (XDR writes are never re-shipped)
DC2 daemon ──BATCH_ACK──▶ DC1 daemon: 9. LST advances, checkpoint in _ce_xdr
```

## 3. 데이터 모델

| 개념 | 표현 |
|---|---|
| **stamp** | (LUT 40비트 ms, src-id 8비트)이며 사전식으로 비교한다. 와이어에서는 op마다 8바이트로 실린다. 비트 63..56이 src, 39..0이 LUT다. |
| **레코드 LUT(HLC)** | 로컬 쓰기는 `lut = max(now, rec.lut + 1)`로 정한다. XDR 적용은 `lut = max(old_lut, max bin stamp, 원본 rec-lut)`로 정한다. **원본의 LUT를 유지**하고 도착 시각은 쓰지 않는다. |
| **bin 메타** | bin마다 LUT와 src-id를 저장한다(CE의 flat 포맷 필드를 살렸다). `lut == 0`은 "레코드 LUT와 같음", `src == 0`은 "로컬 출처"라는 뜻이다. |
| **bin tombstone** | 값 없이 stamp만 있는 bin이다. 지워진 bin이 늦게 도착한 옛 쓰기로 되살아나는 것을 막는다. |
| **delete floor** | 예약 bin `__xdr_floor__`에 저장되는 레코드 수준 삭제 stamp다. floor보다 **엄격히 오래된** bin은 모두 tombstone으로 취급한다. |
| **bin cemetery** | live bin이 하나도 없는 레코드다. 인덱스에는 남지만 클라이언트에는 not-found로 보인다. |
| **void-time** | 절대 만료 시각이다. 병합은 레코드 LUT 기준 LWW로 하고(4장), 동률일 때만 max-merge(0 = 무기한 우선)로 정한다. |
| **변경 링** | XDR namespace마다 메모리 링 하나를 둔다. 엔트리는 (digest, lut) 28바이트이고 기본 4,194,304개(112MiB)다. 서버 환경 변수 `CE_XDR_RING_ENTRIES`로 바꾼다. 덮어쓰면 `lost_upto_lut`이 올라간다. |
| **예약 set `_ce_xdr`** | 데몬의 진행 기록과 클러스터 공유 메타가 저장되는 set이다(9.2절). 링에 넣지 않으므로 다른 DC로 복제되지 않는다. |

## 4. 병합 규칙

상태는 "레코드 = (floor F, bin마다 (stamp, 값 또는 tombstone))"이다. 원소마다 큰 stamp를 고르는 방식이므로 **교환·결합·멱등**이 성립한다. 같은 변경을 여러 번, 어떤 순서로 받아도 결과가 같다. 모든 stamp가 모든 DC에 도달하면 두 DC는 같은 상태로 수렴한다.

| 연산 | 규칙 |
|---|---|
| 로컬 쓰기 | 쓴 bin에 `(t, local)`을 찍는다. NULL 쓰기와 bin 삭제는 tombstone `(t, local)`이 된다. 기존 bin LUT가 현재 시각보다 60초 넘게 앞서면 거부한다(skew 상한). |
| 로컬 삭제 | 삭제를 쓰기로 바꾼다. 모든 bin을 tombstone으로 만들고 `F = (t, local)`로 둔 뒤 cemetery로 만든다. |
| replace | "전체 tombstone + 새 bin"으로 처리한다. 새 bin은 floor와 stamp가 같아서 살아남는다. |
| XDR 적용(bin) | `cur = bin 있음 ? stamp(bin) : F`. **들어온 stamp > cur일 때만** 반영한다. 같으면 무시한다(멱등). |
| XDR 적용(floor) | `F_in > F`이면 F를 올리고, F 이하인 bin을 tombstone으로 정리한다. |
| 결과 | 하나라도 반영되면 OK, 모두 지면 `LOST_CONFLICT`다. 데몬은 둘 다 정상 처리로 본다. |
| void-time | 들어온 rec-lut > 기존 rec-lut이면 들어온 값, 작으면 기존 값을 쓴다. 같으면 max-merge(0 = 무기한 우선)다. 그래서 **TTL 단축도 전파**된다. |
| 만료된 쪽의 복원 | 한쪽에서 만료된 레코드는 다른 쪽의 더 늦은 쓰기가 오면 **전체 bin과 함께** 되살아난다. 그래서 기본값으로 레코드의 모든 bin을 보낸다(`ship-local-bins-only false`). |

LWW이므로 **같은 bin에 대한 진짜 동시 쓰기**, 카운터, CDT 동시 연산에서는 한쪽 결과가 사라진다. 결과는 결정적이라 두 DC가 같은 값을 남긴다.

## 5. 서버 패치 (`patches/ce-xdr.patch`, 22개 파일)

| 파일 | 변경 |
|---|---|
| `as/include/base/xdr_ext.h`, `as/src/base/xdr_ext.c` (신규) | 변경 링, type-5 제어 명령(6장)과 응답 예산, tomb raider, floor/tombstone 헬퍼, stamp 인코딩, cold start용 cemetery 복원 헬퍼 |
| `as/src/transaction/rw_utils_ce.c` | bin 단위 resolve, stamp 적용, 삭제를 쓰기로 변환, HLC, void-time LWW, 실패 시 unwind. field 251(void-time + rec-lut + 플래그) 처리, 없는 레코드에 온 delta는 `NOT_FOUND`로 거부. XDR 쓰기의 stamp 검증(40비트 이내, 시계 + 7일 이내), 로컬 쓰기의 skew 상한(다른 DC가 찍은 stamp만 따진다) |
| `as/src/storage/drv_common_ce.c`, `drv_ssd_ce.c`, `drv_mem_ce.c` | **cold start**: 파일에서 읽은 레코드의 `xdr_write`, cemetery 비트와 tombstone 통계를 인덱스에 되살린다. 같은 레코드의 더 새 버전을 만나 live ↔ cemetery가 바뀌는 경우도 맞춘다. cemetery는 set index에 넣지 않는다. cold start가 끝나면 `xdr_ext_cold_start_done()`을 부른다: `conflict-resolve-writes`가 꺼진 ns에 cemetery가 남아 있으면(예전에 켜져 있던 ns) 그때 모두 버린다 — 로드 중에는 옛 사본을 가리는 역할을 하고, 그 뒤에는 회수할 주체(safe-LUT)가 없기 때문이다. **장치 표식**: XDR ns는 device/file 헤더의 flags에 `0x80 \| 0x02`를 세운다(`XDR_EXT_DEVICE_MARK`). `0x02`는 CE가 없앤 `single-bin`의 자리라, 순정 CE는 이 파일에서 "single-bin is no longer supported"로 기동을 거부한다. 패치 서버는 `0x80`이 함께 있으면 XDR 표식으로 보고 통과시킨다(`0x80` 없이 `0x02`만 있으면 순정과 똑같이 거부). 예전 빌드가 쓴 파일은 첫 기동 때 표식이 붙는다. |
| `as/src/base/bin_ce.c`, `record_ce.c`, `as/src/storage/flat_ce.c` | bin tombstone 상태, cemetery 통계와 set-index 처리, src-id와 cemetery 플래그 영속화 |
| `as/src/base/record.c` | **replica 쓰기는 링에 넣지 않는다.** 레코드는 그 쓰기를 실행한 master의 데몬만 보낸다. |
| `as/src/transaction/write.c`, `read_touch.c`, `as/src/base/udf_record.c` | replace 시 기존 bin 읽기, read-touch와 UDF에서 bin LUT 고정. read-touch는 XDR이 쓴 레코드에서도 로컬 변경으로 링에 들어간다(TTL 연장 전파). |
| `as/src/transaction/delete_ce.c` | XDR ns에서 batch/내부 삭제를 거부한다(floor 없는 삭제 방지). |
| `as/src/base/cfg.c`, `cfg_info.c` | `xdr { src-id }`, `conflict-resolve-writes`, `xdr-tomb-raider-period` 허용. 서버의 `dc` 컨텍스트는 거부한다. XDR ns의 `conflict-resolution-policy`를 `generation`으로 바꾸는 동적 설정은 거부한다. |
| `as/src/base/xdr_ce.c` | 훅을 xdr_ext에 연결한다. XDR로 들어온 쓰기는 링에 넣지 않는다(루프 방지). |
| `as/src/Makefile` | `xdr_ext.c` 빌드 |
| `as/include/fabric/hb.h`, `as/src/fabric/hb.c`, `as/include/base/cfg.h`, `as/include/storage/storage.h` | **CE 빌드 제한 해제**(XDR과는 별개). 네 상수 모두 `#ifndef`로 감싼 컴파일 상수다. `AS_CLUSTER_SZ` 8 → 256(클러스터 노드 수이자 mesh seed 수. 2의 거듭제곱이고 succession 인덱스가 `uint8_t`라 256이 상한), heartbeat가 따로 가진 상한 `ASC`(`2 << 2`) → `AS_CLUSTER_SZ`, `AS_NAMESPACE_SZ` 2 → 32, `AS_NODE_STORAGE_SZ` 5 TiB ÷ 8 → 0(기동할 때의 "Community Edition limit exceeded" 검사를 하지 않는다). `ASC`를 빼면 9번째 노드가 heartbeat 단계에서 무시된다. |

기동 검사:
- `conflict-resolve-writes true`인 namespace가 있는데 `src-id`가 없으면 기동하지 않는다.
- XDR ns에 eviction이 설정되어 있어도 기동하지 않는다.
- XDR ns의 `conflict-resolution-policy`는 `last-update-time`으로 고정한다(설정값과 무관). 클러스터 안의 migration과 duplicate resolution도 더 늦은 버전이 이기게 하기 위해서다. cold start와 replica 쓰기는 순정 CE도 이미 LUT 기준이다. 순정 기본값 `generation`이면, 영속 노드가 빠져 있는 사이 삭제 → cemetery 회수 → 재생성된 레코드에 대해 복귀한 노드의 옛 사본(generation이 더 큼)이 이겨서 이 DC만 옛 값으로 되돌아가고, 그 변경은 링에 들어가지 않으므로 다른 DC와 영구히 어긋난다. 레코드 LUT는 로컬 쓰기에서 `max(now, last+1)`, XDR 쓰기에서 `max(기존, 들어온 값)`이라 뒤로 가지 않는다. LUT가 같으면 generation으로 가린다(XDR 쓰기가 LUT를 올리지 않고 bin만 바꾼 경우).
- XDR ns가 없으면 링도 만들지 않으므로 **stock CE와 똑같이 동작**한다(위의 제한 세 가지만 다르다).

## 6. 서버 ↔ 데몬 제어 프로토콜

- 데몬은 일반 클라이언트 프로토콜로 로컬 노드(127.0.0.1)에 연결한다.
- 제어 명령은 **type-5 메시지**의 custom field 250에 담는다. 서버는 loopback 피어가 보낸 것만 처리한다.

| 명령 | 요청 | 응답 / 의미 |
|---|---|---|
| `PULL` 1 | from-seq, max | 서버 epoch, 링 범위(oldest/start/end), `lost_upto_lut`, (digest, lut)[]. 데몬 커서가 oldest보다 뒤처졌으면 **gap**이다(7.2절). |
| `READ_META` 2 | digest[], [플래그 `0x01 BUDGET`] | 레코드마다 found(0 없음, 1 있음, 2 읽기 오류, 3 읽지 않음)와 모든 bin, stamp, tombstone, floor, void-time, rec-lut, cemetery 플래그. BUDGET이면 응답이 8MiB를 넘은 뒤의 digest는 읽지 않고 found 3으로 돌려준다(첫 레코드는 항상 읽는다). 데몬은 그것들을 다시 요청한다. |
| `SCAN` 3 | 파티션 범위, since-LUT, [masters-only], [resume digest], [플래그 `0x01 BUDGET`] | `last_update > since`인 레코드의 digest. 파티션당 `CE_XDR_SCAN_MAX`(기본 20만)를 넘으면 잘라서 주고, 데몬이 마지막 digest부터 이어서 요청한다. BUDGET이면 응답 전체가 그 2배를 넘은 뒤의 파티션은 (미완료, 0건)으로 돌려주고 데몬이 처음부터 다시 요청한다. masters-only면 이 노드가 master가 아닌 파티션은 빈 결과로 끝난다. |
| `SET_SAFE_LUT` 4 | lut | tomb raider가 이 값보다 오래된 cemetery를 회수한다. 단조 증가만 허용하고, 서버 시각 − 1초를 넘지 못한다. |
| `STATUS` 5 | — | 서버 epoch, 링 next/lost/overwritten, src-id, safe-LUT, tombstone 수, 회수 수, 서버 시각, 레코드 수 |
| `CLUSTER` 6 | — | 클러스터 키, 자기 node-id, at-rest 여부, master 파티션 수, succession 노드 목록, **master 파티션 비트맵(4096비트)** |

데몬은 다음 형식의 **XDR write**로 반영을 요청한다.
- `INFO1_XDR` 비트
- op마다 8바이트 stamp(tombstone은 NULL particle)
- field 251: void-time(be32) + 원본 rec-lut(be64) [+ u8 플래그: `0x01 DELTA`]. DELTA면 레코드가 이 쓰기 전에 없던 경우(generation 0) `AS_ERR_NOT_FOUND`로 거부한다(8.6절).

일반 쓰기처럼 proxy와 replica 복제를 거치므로, 받은 노드가 master가 아니어도 된다. 제어 명령과 달리 XDR write는 loopback이 아닌 곳에서도 받는다. 데몬은 레코드를 파티션 master에 직접 보낸다(8.7절).

## 7. 데몬 구조와 전송 경로

### 7.1 스레드

| 구성요소 | 역할 |
|---|---|
| shipper (peer당 1) | 연결(스트림 N개, TLS, HELLO)과 PULL → digest 중복 제거 → READ_META → delta 선별 → BATCH 전송을 맡는다. 배치는 스트림에 round-robin으로 나누고 최대 `max-inflight-batches`(64)개를 ack 없이 보내 WAN RTT를 숨긴다. heartbeat로 자기 LST와 클러스터 LST를 알린다. 복구, scan catch-up, handoff 스캔도 실행한다. |
| receiver | 연결마다 하나씩 둔다(최대 `max-connections`). 프레임을 해석해 배치를 **apply pool**에 넘긴다. 배치는 동시에 적용해도 LWW라 결과가 같다. ack는 연결별 acker가 순서대로 보낸다. 일시 오류는 재시도한다. HELLO를 받기 전에는 64KiB 프레임만 읽고, TLS 핸드셰이크와 HELLO를 `peer-timeout-ms` 안에 마치지 못한 연결은 끊는다. 연결이 끊기면 그 연결이 넣어 둔 배치는 적용하지 않고 버린다(보낸 쪽이 다시 보낸다). |
| apply pool | `apply-threads`(32)개 워커가 레코드마다 파티션 master 노드 연결로 XDR write를 보낸다(워커마다 노드별 연결). master를 모르거나 접속이 실패하면 로컬 노드로 보내고, 그 노드는 5초 동안 피한다. |
| router (1초) | 로컬 노드의 `node`, `peers-clear-std`로 클러스터 노드 주소를, 노드마다 `replicas:max=1`로 master 비트맵을 얻어 파티션 → 노드 표를 만든다. 같은 파티션을 두 노드가 주장하면 regime이 큰 쪽을 쓴다. |
| admin | `admin-listen`(기본 127.0.0.1:3101)에서 STATS/PAUSE를 받는다(평문). |
| publisher (1초) | 클러스터 뷰 갱신(파티션 획득 감지), epoch 확인, 진행 기록, 클러스터 LST와 safe-LUT 계산, 알람, 떠난 노드 기록 정리, 통계 로그를 맡는다. |
| metrics | `metrics-listen`(기본 0.0.0.0:9146)에서 `GET /metrics`, `/`, `/health`를 응답하는 작은 HTTP 서버다. |

### 7.2 LST와 전송 경로

**LST**(last shipped time)는 "이 stamp보다 작은 로컬 변경은 모두 peer에 반영됐다"는 기준선이다. shipper는 STATUS를 볼 때마다 (링 next-seq, 서버 시각) 쌍을 **mark**로 기억한다. 그 seq 아래의 변경은 모두 그 시각까지 일어났고, 그 뒤의 변경은 그 시각 이후로 찍힌다. 링을 어떤 mark의 seq까지 보내고 ack를 받으면 LST를 `그 mark의 시각 − lst-margin-ms`로 올린다. margin은 링에 아직 들어오지 않은 진행 중 쓰기를 감안한 여유다. 보낸 레코드의 stamp로는 올리지 않는다. 초당 1,000번 넘게 쓰이는 레코드의 stamp는 시계보다 앞서 가기 때문이다(HLC).

**종료**: SIGTERM을 받으면 shipper, publisher, listener를 join하고, 받은 연결들의 소켓을 닫아 그 스레드들이 모두 끝나기를 기다린 다음 apply pool과 router를 join한다. ack를 받지 못한 배치는 상대가 다시 보낸다(멱등).

**메모리**: 데몬이 계속 쥐는 것은 스트림별 zstd 문맥, peer별 ack 캐시(약 10MB), 스레드 스택뿐이고 큐는 없다. 배치와 레코드 버퍼는 처리하는 동안만 산다. 기동할 때 glibc의 mmap·trim 임계값을 128KiB로 고정한다. 고정하지 않으면 glibc가 큰 버퍼를 처음 해제할 때 임계값을 그 크기(최대 32·64MiB)로 올리고, 그 뒤로는 스레드별 arena(apply 스레드 32개 등)가 각자 그만큼의 빈 메모리를 계속 쥔다. 700KB 레코드 450건을 받은 뒤 상주 메모리가 180MB에 머물던 것이 고정 후 34MB로 돌아온다. publisher가 60초마다 `malloc_trim`도 부른다.

```
                 ┌─────────────── normal ───────────────┐
 start ─▶ recovery(LST) ─▶ ring shipping ◀───────────────┘
              ▲               │ gap (ring overwritten)        ─┐
              │               │ server restart (epoch change)  │
              │               │ ship failure / reconnect       ├─▶ recovery: SCAN since LST
              │               │ remote cluster epoch change ───┘    (all bins if resync_all)
              │               │ backlog > max(scan-catchup-min-backlog, ns records)
              │               └─▶ scan catch-up (once per changed record, cheaper than the ring)
              │ partition gained (failover / migration)
              └── handoff scan: masters-only, from the cluster floor, LST held meanwhile
```

- 모든 경로가 결국 "LST 이후에 바뀐 레코드를 현재 상태로 다시 보낸다"로 끝난다. 반영이 멱등이므로 겹쳐 보내도 안전하다.
- 단절이 얼마나 길든 경로는 같다. 시간은 단절 중 바뀐 **서로 다른 레코드 수**에 비례한다.
- 데몬은 단절 중 큐에 쌓아 두지 않으므로 메모리가 늘지 않는다.
- LST는 1초마다 `_ce_xdr`에 기록(checkpoint)된다. 데몬이 재시작하면 그 값부터 복구한다.

## 8. 데몬 ↔ 데몬 프로토콜과 WAN 전송

### 8.1 계층

```
 BATCH / ACK / HEARTBEAT ...          (protocol v3, 8.2)
 frame: u32le len | u8 type | payload  type bit 0x80 = payload is zstd (8.4)
 TLS 1.3: pre-shared key or certificates (8.5, optional but required on a WAN)
 TCP :3100 × peer-streams              (8.3)
```

### 8.2 프레임 (v3)

| 프레임 | 내용 |
|---|---|
| `HELLO` | u8 버전(3), u8 src-id, str16 dc-name, str16 namespace, u64 node-id, u8 features(`FEAT_ZSTD`) |
| `HELLO_ACK` | u8 src-id, str16 dc-name, u64 **클러스터 epoch**, u64 node-id, u8 수락한 features. 보내는 쪽은 src-id가 0이거나 자기와 같거나, dc-name이 기대한 peer가 아니면 끊는다. 이 프레임 다음부터 압축한다. |
| `BATCH` | uv batch-id, uv 레코드 수, uv base-lut, 레코드[] |
| `BATCH_ACK` | uv batch-id, uv applied, uv lost, uv skipped, uv failed, uv n, **need-full digest[20] × n** |
| `HEARTBEAT` / `HB_ACK` | 보내는 노드의 LST, 보내는 **클러스터**의 LST / 클러스터 epoch. 모든 스트림에서, 배치가 하나도 날아가는 중이 아닐 때만 보낸다(받는 쪽은 조용한 스트림을 `peer-timeout-ms` 뒤에 끊는다). epoch은 첫 스트림의 응답에서 읽는다. |
| `STATS` / `PAUSE` | 관리 포트 전용(TLS를 끈 경우만 peer 포트에서도, HELLO 전에 한해). |

레코드(uv = unsigned LEB128, sv = zigzag varint):

```
uv flags (CEMETERY | DELTA | SET | KEY) · digest[20] · uv void-time
sv (rec-lut − 앞 레코드 rec-lut)        ← 배치 안에서 차이만
[strv set] [strv key] · uv n-bins · [u8 기본 src]
bin × n:  u8 h (TOMB | SRC | LUT_EQ | INT) · strv 이름
          [sv (rec-lut − bin lut)] (LUT_EQ면 생략) · [u8 src] (기본 src와 다를 때만)
          tomb이 아니면 u8 particle 타입 · INT면 sv 정수, 아니면 strv 값
```

v2(고정폭 정수, 길이 str8/str32)와 비교하면 레코드 헤더는 약 40B에서 약 27B로, 정수 bin은 약 24B + 이름에서 약 4~8B + 이름으로 준다(그 뒤 zstd). 받는 쪽은 HELLO의 버전에 따라 v2와 v3를 모두 해석하고, ack도 그 버전으로 쓴다. 보내는 쪽은 v3만 쓴다. 그래서 한 DC씩 올리면 먼저 올린 쪽에서 나가는 방향만 잠시 멈추고, 상대가 올라오면 LST부터 따라잡는다.

### 8.3 다중 스트림

- 원격 데몬 하나에 `peer-streams`(기본 2)개 연결을 연다. 배치는 round-robin으로 나누고, ack는 **보낸 순서대로** 기다린다. 각 스트림은 받은 순서대로 ack하므로, 맨 앞 배치의 스트림에서 다음에 오는 ack가 곧 그 배치의 ack다.
- 창 = `peer-streams × max-inflight-batches × batch-records`. 처리량 상한은 대략 창 ÷ RTT다. 스트림을 늘리면 TCP 혼잡 창과 손실 복구도 연결마다 따로 돌아서, 손실이 있는 장거리 링크에서 하나의 연결보다 처리량이 훨씬 높다.
- 스트림 하나라도 실패하면 링크 전체를 닫고 다시 연결한 뒤 LST 이후를 다시 보낸다. 중복은 LWW라 무해하다.

### 8.4 압축

- HELLO/HELLO_ACK로 양쪽이 동의하면 연결의 **방향마다 zstd 스트림 하나**(level `compression-level`, window 8MiB)를 쓴다.
- 프레임마다 `ZSTD_e_flush`라서 프레임 하나가 따로 풀리고 지연이 늘지 않는다. window가 프레임을 넘어가므로, 앞서 보낸 set·bin 이름·값의 반복이 뒤 배치에서 사전처럼 쓰인다.
- 128B 미만 payload(ack, heartbeat)는 압축하지 않는다. 받는 쪽은 압축 해제 크기를 512MiB로 제한한다.

### 8.5 보안

**기본: TLS 1.3 외부 PSK(`peer-key`)**

- DC 쌍마다 32바이트 키를 양쪽 설정에 둔다. 인증서가 필요 없다.
- PSK identity는 `<접속하는 DC>.<키 id>`이고, 키 id는 `SHA-256("aerospike-ce-xdr psk id v1" ‖ key)`의 앞 8바이트(16진수)다. 받는 쪽은 이 값으로 키를 고른다(교체 중 여러 키). 키 자체는 드러나지 않는다.
- 키는 `TLS_AES_128_GCM_SHA256`에 묶인다. 서버가 다른 해시의 suite를 고르면 OpenSSL이 PSK를 버리므로, PSK를 쓰면 TLS 1.3 suite를 SHA-256 계열(AES-128-GCM, ChaCha20-Poly1305)로 제한한다.
- 키 교환은 `psk_dhe_ke`(OpenSSL 기본, `SSL_OP_ALLOW_NO_DHE_KEX`를 켜지 않음)다. 키가 나중에 새어도 지난 트래픽은 풀리지 않는다.
- 보내는 쪽은 `SSL_set_psk_use_session_callback`으로 키를 내민다. 핸드셰이크가 끝난 뒤 `SSL_session_reused`로 서버가 키를 받았는지 확인한다(인증서로 내려가면 실패로 본다).
- 받는 쪽은 `SSL_CTX_set_psk_find_session_callback`으로 identity → 키를 찾는다. 찾으면 그 키의 DC를 SSL에 기록한다. 모르는 identity면 PSK 없이 진행되고, 인증서가 없으니 핸드셰이크가 실패한다. 피어 검증을 켠 채 PSK를 resumption으로 쓰려면 session id context가 있어야 한다(`SSL_CTX_set_session_id_context`).
- HELLO 단계: `peer-key`가 있는 DC라면 **링크를 인증한 키의 DC == HELLO의 dc-name**이어야 받는다.

**선택: 인증서(mutual TLS)**

- `tls-cert`, `tls-key`, `tls-ca`를 주면, `peer-key`가 없는 peer와 인증서로 붙는다. 최소 버전은 1.3이고, `tls-min-version 1.2`면 1.2도 허용하되 ECDHE + AES-GCM/ChaCha20만 쓴다.
- 보내는 쪽: 상대 인증서가 CA에 연결되고 `tls-name <peer>`(기본: peer DC 이름)를 DNS SAN/CN으로 갖는지 확인한다(`SSL_set1_host`).
- 받는 쪽: 클라이언트 인증서를 요구한다(`VERIFY_FAIL_IF_NO_PEER_CERT`). HELLO의 dc-name이 설정된 peer여야 하고, 그 DC의 `tls-name`이 클라이언트 인증서에 있어야 한다(`X509_check_host`).

**공통**

- 하나라도 켜면 전부 암호화다. `peer-key`도 인증서도 없는 peer가 있으면 기동을 거부한다. 압축, 재협상, 세션 티켓은 끈다.
- 망 제한은 서버 방화벽이 기본이다. 데몬의 `peer-allow`(CIDR)는 선택이며, 목록 밖의 주소는 accept 직후 끊는다(IPv4-mapped IPv6 포함).
- 관리 분리: STATS/PAUSE는 `admin-listen`(기본 loopback)으로 옮겼다. TLS를 켜면 peer 포트는 관리 요청을 받지 않는다.
- 구현: TLS 소켓은 non-blocking이고 대기는 `poll()`로 한다. 수신 연결에서는 reader와 acker 두 스레드가 SSL 객체 하나를 쓰므로, SSL 호출은 mutex로 직렬화하고 대기는 mutex 밖에서 한다. 그래서 오래 기다리는 read가 write를 막지 않는다.

### 8.6 delta와 need-full

보내는 쪽은 원격이 이미 가진 bin을 보내지 않는다. 레코드마다 다음을 계산한다.

```
since = min(이 노드 LST, 클러스터 LST)       ← 이보다 작은 stamp는 원격에 모두 있다 (resync_all이면 0 = 전체)
floor = max(since, acked[digest] + 1)        ← acked: 원격이 ack한 그 레코드 상태의 최대 bin stamp
보낼 bin = src == 로컬 DC 이고 lut ≥ floor 인 bin
비었으면 가장 최신 bin 하나 (touch처럼 void-time만 바뀐 경우를 위해)
일부만 보내면 DELTA 플래그
```

- **acked 캐시**: peer마다 direct-mapped 2^18칸(digest, upto, gen)이다. ack를 받은 배치의 레코드만 넣는다. **클러스터가 바뀌면**(다른 노드가 이 레코드에 더 낮은 stamp를 썼을 수 있음) 그리고 **원격 epoch이 바뀌면**(원격 데이터 유실) generation을 올려 전부 무효로 만든다. 같은 노드에서는 HLC 때문에 새 로컬 stamp가 레코드의 기존 stamp보다 항상 크므로 upto 아래에 새 bin이 생기지 않는다.
- **원격 출처 bin**은 delta에서 보내지 않는다. 그 bin을 만든 DC가 원격에 직접 보낸다(full mesh 전제). cemetery 레코드(삭제)는 항상 전체를 보낸다.
- **need-full**: 서버는 field 251의 플래그 바이트(`XDR_WRITE_F_DELTA`)를 보고, 레코드가 없던 상태(generation 0, 새로 만들거나 만료된 레코드)면 `AS_ERR_NOT_FOUND`로 거부한다. 수신 데몬은 그 digest를 ack의 need-full 목록에 넣는다. 보내는 쪽은 `ship_digests`가 끝나기 전에 그 레코드들을 전체 상태로 다시 보낸다. 그래서 LST를 올릴 때는 원격이 레코드 전체를 갖고 있다.

### 8.7 직접 적용 (router)

- 1초마다 로컬 노드에서 `node`와 `peers-clear-std`(`gen,port,[[NODEID,tls,[addr[:port],...]],...]`)를 읽어 노드 주소를 얻는다. 노드마다 `replicas:max=1`(`ns:regime,1,<base64 4096-bit>`, 비트 순서 `0x80 >> (pid & 7)`)을 읽어 master 표를 만든다.
- apply 워커는 노드 인덱스별 연결을 들고, 레코드의 파티션 master로 XDR write를 보낸다. 자기 노드가 master면 loopback 연결을 쓴다.
- 표가 낡았으면 받은 노드가 proxy한다(정확성 영향 없음). 접속이 안 되면 로컬 노드로 보내고 그 노드를 5초간 피한다. `apply_route_total{route}`와 `apply_direct_fallbacks_total`로 본다.

## 9. 클러스터

### 9.1 누가 보내나

- 링에는 **master가 실행한 쓰기만** 들어간다. replica는 기록하지 않는다. 그래서 RF와 관계없이 레코드당 한 번만 전송되고, N대면 데몬 N개가 나눠서 보낸다.
- 받는 쪽 데몬은 자기 노드에 쓰고, master가 아니면 서버가 master로 proxy한다.

### 9.2 공유 메타 (`_ce_xdr` set, 노드마다 bin 하나, 이름 = 키 + base36 node-id)

| 레코드 | bin | 의미 |
|---|---|---|
| `out:<dc>-><peer>` | `L<node>`, `T<node>`, `E<node>`, `R<node>` | 노드가 발행한 LST(handoff hold 반영), 기록 시각, 알고 있는 원격 epoch, resync_all 여부 |
| `in:<dc><-<peer>` | `I<node>` | 그 노드가 heartbeat로 받은 **원격 클러스터 LST** |
| `epoch:<dc>` | `e` | 무작위 클러스터 epoch. create-only로 만들고, 3번 연속 확인에서 없을 때만(=클러스터 전체 데이터 유실) 다시 만든다. |

- 이 레코드들은 RF대로 복제되므로 노드 하나가 죽어도 남는다.
- 쓰기는 일반 as_msg라 클러스터 어디서든 proxy된다.

### 9.3 클러스터 floor와 safe point

```
cluster LST (floor) = min over current nodes of L<node>        (a node missing → unknown, no GC)
                      + departed nodes for departed-safe-grace-ms (60 s)
                      + departed nodes' L for recovery floors for departed-retain-ms (1 h)
inbound             = max over nodes of I<node>                (what the remote cluster has applied here)
safe-LUT            = min(cluster LST, inbound)  ──SET_SAFE_LUT──▶ every node's tomb raider
```

safe-LUT 아래의 tombstone은 다음이 모두 확인된 것이다.
- 이 클러스터의 모든 노드가 원격에 보냈다.
- 원격 클러스터의 모든 노드도 이쪽에 보냈다.

그래서 회수해도 옛 쓰기가 늦게 도착해 레코드가 되살아날 수 없다.

### 9.4 파티션 인계 (failover, migration)

```
node n1 dies ──▶ n2, n3 become masters of n1's partitions (stock CE)
publisher (n2): CLUSTER bitmap shows gained pids
   ──▶ GainWork{pids, since = cluster floor (includes n1's last L), n}
   ──▶ eff LST held at `since` until done        (safe point cannot pass it)
   ──▶ SCAN masters-only on gained pids since floor, paged (resume digest)
   ──▶ ship current state of every changed record ──▶ release hold
```

- 죽은 노드가 보내지 못한 변경은 replica에 남아 있다. 새 master가 floor부터 다시 보내므로 빠지지 않는다.
- 파티션을 **잃은** 노드는 이미 기록한 변경을 계속 보낸다. 레코드가 이미 넘어가서 못 보낸 것이 있으면 `handoff-grace-ms`(30초) 동안 자기 LST를 그 아래에 둔다(skip_hold). 새 master의 복구 지점이 그것을 덮게 하려는 것이다.
- 원격 노드 하나가 재시작해도 클러스터 epoch은 그대로라 전량 재전송이 일어나지 않는다. 클러스터 전체가 데이터를 잃었을 때만 epoch이 바뀌고, 그러면 원격 데몬들이 `resync_all`로 출처와 관계없이 모든 bin을 다시 보낸다.

## 10. 삭제와 tombstone 회수

1. 클라이언트 단건 delete를 받으면 서버가 floor와 tombstone을 쓰는 쓰기로 바꾼다. 레코드는 cemetery가 되고 링에 들어간다.
2. 데몬이 cemetery 상태(floor 포함)를 그대로 보낸다. 받은 쪽도 cemetery가 된다.
3. tomb raider(`xdr-tomb-raider-period`, 기본 120초)는 safe-LUT보다 오래된 cemetery만 지운다.
4. 단절 중에는 safe-LUT가 멈추므로 tombstone이 **단절 내내 보존**된다. 시간 기반 강제 회수는 없다. 삭제가 많으면 메모리가 늘어나므로 `tombstones` 지표와 서버 메모리를 감시해야 한다.

UDF 삭제는 floor 없이 bin tombstone만 남긴다. batch 삭제와 내부 삭제는 XDR ns에서 거부한다.

## 11. 장애 처리

| 상황 | 감지 | 처리 |
|---|---|---|
| WAN 단절 / blackhole | send/recv 타임아웃(`peer-timeout-ms` 10초), keepalive | 재연결(주소 순환, 백오프 ≤ 1초) 후 LST부터 복구한다. 단절 중에는 tombstone이 보존된다. |
| 데몬 재시작 | — | checkpoint의 LST(같은 노드와 retain 안의 노드 기록 중 floor)부터 복구한다. |
| 로컬 서버 재시작 | STATUS/PULL의 서버 epoch 변경 | 링을 신뢰하지 않고 LST부터 복구한다. 영속 ns는 cold start가 XDR 상태를 되살리고 클러스터 epoch 레코드도 남으므로 상대 DC는 전량 재전송을 하지 않는다. |
| 큰 레코드 | READ_META 응답 예산(found 3) | 응답 하나(수 MiB)를 배치 하나로 보내고 나머지를 다시 요청한다. ack 대기 중인 배치는 개수와 바이트(64MiB)로 제한한다. |
| 읽지 못하는 로컬 레코드 | READ_META found 2 | 3번 다시 읽고, 그래도 안 되면 ERROR 로그(digest)를 남기고 건너뛴다(`peer_read_errors_total`). 레코드 하나가 복제 전체를 세우지 않게 한다. |
| 말이 없거나 과도한 연결 | HELLO 전 기한, 프레임 상한, `max-connections` | 끊는다(`inbound_rejected_total`). |
| 링 overflow | 커서 < oldest | LST부터 SCAN으로 메운다. |
| 영속 노드가 옛 사본을 들고 복귀 | migration | XDR ns는 `last-update-time`으로 가리므로 더 늦은 버전이 남는다(5장 기동 검사). cemetery가 회수된 뒤 **재생성되지 않은** 삭제는 그 노드의 옛 사본이 되살아날 수 있다(README 6장). |
| 노드 장애, migration | CLUSTER 비트맵 | 9.4절의 handoff 스캔 |
| 데몬이 없는 노드 | `nodes_reporting < cluster_size` | 클러스터 LST를 모르는 것으로 보고 회수를 멈춘다(`CeXdrNodeNotReporting`). |
| 원격 클러스터 데이터 유실 | HELLO_ACK/HB_ACK epoch 변경 | LST를 0으로 되돌리고 `resync_all`로 전량 재전송한다. |
| 시계 오차 | 로컬 쓰기 skew 상한(60초) | NTP가 전제다. 오차만큼 "최신"의 판정이 흔들린다. |

## 12. 배포, 패키지, 버전

### 12.1 패키지와 설치되는 것

```
aerospike-ce-xdr-server-8.1.2.5-4-<distro>        aerospike-ce-xdr-8.1.2.5-4-<distro>
 ├ /usr/bin/asd (patched), asd-coldstart           ├ /usr/bin/aerospike-ce-xdr
 ├ /usr/lib/systemd/system/aerospike.service       ├ /usr/lib/systemd/system/aerospike-ce-xdr.service
 ├ /etc/aerospike/aerospike.conf        (conffile) │    (DynamicUser, After=aerospike.service, not enabled)
 ├ /etc/sysconfig/aerospike             (conffile) ├ /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf (conffile)
 │    CE_XDR_RING_ENTRIES / CE_XDR_SCAN_MAX         └ /usr/share/doc/aerospike-ce-xdr/{README.md, README.ko.md, monitoring/}
 ├ /etc/aerospike/sample/aerospike_ce_xdr.conf
 ├ /opt/aerospike/... (+ doc/ce-xdr.patch)
 └ Provides/Conflicts/Replaces aerospike-server-community
```

- 두 패키지를 양쪽 DC의 **모든 노드**에 설치한다.
- 서버 패키지는 stock `aerospike-server-community`를 그 자리에서 대체한다. 이름이 달라서 stock 저장소의 업그레이드가 패치 서버를 덮어쓰지 못한다.
- 데몬 서비스는 설정의 필수 3줄(`dc-name`, `namespace`, `peer`)을 채우기 전에는 기동을 거부한다. 설치 직후 자동으로 켜지지 않는다.

### 12.2 버전

- 버전은 **하나**다. `VERSION`이 고정한 CE 버전이고, 이것이 릴리스 버전이자 패키지·데몬 버전이다.
- 빌드할 upstream 커밋은 `packaging/server.commit`에 둔다.
- 같은 서버에서 XDR만 고친 재릴리스는 `8.1.2.5-3`처럼 리비전을 붙인다.
- `asd --version`은 upstream과 같은 `8.1.2.5`를 보여 준다(도구 호환).
- `packaging/update_server.sh`가 upstream master의 "Publish CE vX to master" 커밋에서 최신 공개 CE를 찾는다. 공개되지 않은 submodule을 참조하는 vX 태그(예: v8.2.0.0)는 건너뛴다.

### 12.3 빌드와 릴리스 흐름

```
VERSION + packaging/server.commit
   └▶ packaging/build_packages.sh <distro>
        pristine checkout (temps/pkg-src) ─▶ docker builder per distro
          apply patches/ce-xdr.patch ─▶ make (version pinned, telemetry off) ─▶ daemon make
          stage (upstream layout) ─▶ dpkg-deb / rpmbuild ─▶ dist/<VERSION>/ + SHA256SUMS
   └▶ packaging/smoke_test.sh <distro>: clean container, install, versions, asd + daemon, /metrics
git tag v<VERSION> && push ─▶ .github/workflows/release.yml
   version check ─▶ build+smoke × {ubuntu22.04, ubuntu24.04, debian12, el9} ─▶ GitHub Release
```

릴리스 전에는 `./verify.sh full`을 통과시킨다(README 2.1절). 정적 일치 검사, 단위 테스트와 퍼저, CE 제한을 넘는 구성(9노드, namespace 3개, 노드당 4 TiB)과 순정 CE 대조·순정 CE 클러스터에서의 확장, 네 베드(단일, 3+3, 6+6, 10+10)의 스위트, sanitizer 데몬으로 같은 스위트, 무작위 장애 + 오라클, 메모리, 이전 릴리스에서의 롤링 업그레이드, 데이터 파일 호환, 성능, 패키지를 단계별로 돌린다. push와 PR마다 `.github/workflows/ci.yml`이 `quick` 레벨을 돌린다.

## 13. 설계 결정 기록

| 결정 | 선택 | 이유 |
|---|---|---|
| 전송 위치 | 별도 데몬(EE는 asd 내부) | 사용자 요구사항이다. 서버 패치를 작게 유지해 CE 버전을 따라가기 쉽고, WAN 장애가 asd에 번지지 않는다. 데몬은 서버를 멈추지 않고 교체할 수 있다. |
| 데몬 언어 | C++17, 의존성은 OpenSSL과 zstd뿐 | 사용자 결정. 공개 클라이언트가 op stamp를 지원하지 않아 자체 와이어 코덱이 필요하다. TLS와 압축은 검증된 라이브러리를 쓴다. |
| 충돌 해결 단위 | bin, (LUT, src-id) LWW | 사용자 요구(동시 수정 보존, 최신 우선). EE bin convergence와 같은 의미론이다. |
| LUT | HLC, 거부 없음(+60초 skew 상한) | 관측한 값 위의 로컬 쓰기는 인과적으로 나중이므로 이기는 것이 맞다. 애플리케이션에 재시도 로직이 필요 없다. |
| 삭제 | 모든 삭제를 floor + cemetery로, 양방향 safe point 이후에만 회수 | "삭제 최대한 보장". 늦게 도착한 옛 쓰기에 의한 부활을 원리적으로 막는다. |
| void-time | 레코드 LUT LWW(동률만 max-merge) | 처음 계획은 max-merge였다. TTL 단축이 전파되지 않는 문제가 장시간 단절 테스트에서 드러나 바꿨다. |
| XDR 적용 LUT | 원본 rec-lut 유지 | 적용 시각을 쓰면 클러스터에서 TTL LWW 비교가 전송 지연에 좌우됐다(flaky 테스트로 발견). |
| 링 | namespace당 1개, master만, 메모리 | replica 링과 인계 판정(`lost_upto_lut ≤ LST`) 대신 "인계 = floor부터 스캔"으로 단순화했다. 정확성은 SCAN이 보장한다. |
| 진행 저장소 | 같은 ns의 예약 set `_ce_xdr` | 복제와 내구성을 공짜로 얻고, namespace를 따로 쓰지 않는다(설계 당시 CE는 namespace가 2개까지였다). SMD는 쓰지 않는다. |
| 클러스터 epoch | `_ce_xdr`의 create-only 무작위 값 | 노드 epoch을 쓰면 원격 노드 하나가 재시작할 때마다 전량 재전송이 일어났다. |
| CE 제한 | 서버 패치에서 상수를 올린다(256노드, namespace 32개, 용량 무제한). 빌드 옵션으로 나누지 않는다 | 제한은 값만 바꾸면 되는 컴파일 상수다. 빌드가 하나여야 검증하는 대상도 하나다. 256은 서버 자료구조가 담는 최대다. 한도를 넘긴 클러스터는 순정 CE로 돌아갈 수 없지만, XDR ns의 파일도 이미 그렇다(장치 표식). |
| 메트릭 포트 | 9146 | 공식 aerospike-prometheus-exporter(9145)와 충돌하지 않게 했다. |
| 버전 | CE 버전 하나(`VERSION`) | 릴리스 버전을 따로 두면 헷갈린다(사용자 결정). |
| 서버 패키지 이름 | `aerospike-ce-xdr-server`(stock 대체) | stock 업그레이드가 패치 서버를 조용히 덮어쓰지 못하게 했다. |
| 링크 보안 | TLS 1.3 외부 PSK(DC 쌍별 키, ECDHE) 기본, 인증서 선택, 관리 포트 분리 | 바다 건너 공용망을 지난다(사용자 요구). 인증서 운영이 무겁다는 사용자 판단으로 PSK를 기본으로 했다. 직접 만든 암호화 대신 TLS의 PSK 모드를 써서 재전송·변조 방어를 그대로 얻는다. 인증한 키(또는 인증서)를 HELLO의 DC와 묶어 사칭을 막는다. IP 제한은 서버 방화벽에서 한다(사용자 결정). |
| 전송량 | delta(LST + acked 캐시) + varint v3 + 연결별 zstd 스트림 | 패킷을 최소로(사용자 요구). 넓은 레코드의 bin 하나 수정이 bin 하나 크기로 간다. 연결 단위 스트림이라 배치 사이 반복도 압축된다. |
| delta 안전장치 | 서버가 "없는 레코드에 delta"를 거부 → need-full 재전송 | 원격에서 만료·유실된 레코드가 일부 bin만으로 되살아나지 않게 한다. LST는 전체 재전송 ack 뒤에만 오른다. |
| 다중 스트림 | 같은 원격 데몬에 N개, 전역 FIFO ack | 장거리·손실 링크에서 TCP 하나의 창과 손실 복구가 병목이었다. 순서가 필요 없는 LWW라 ack 순서만 지키면 된다. |
| 수신 적용 | 파티션 master로 직접(router) | 로컬 노드 경유 시 6대 클러스터에서 약 5/6이 proxy 한 번을 더 거쳤다. 표가 틀려도 서버 proxy가 있어 정확성과 무관하다. |
| 영속 스토리지 | cold start에서 XDR 상태(XDR 쓰기 여부, cemetery)를 파일에서 복원 | CE는 재시작이 항상 cold start다. 복원하지 않으면 재시작한 노드에서 삭제(cemetery)가 풀려 지운 레코드가 되살아난다. |
| 순정 CE로의 되돌림 | XDR ns의 device/file 헤더에 표식(없어진 `single-bin` 플래그 + 0x80) → 순정 CE는 기동 거부 | 순정 CE는 XDR bin 메타와 cemetery가 든 레코드를 읽지 못한다. 표식이 없을 때는 그런 레코드를 건너뛰고 기동해, 파일에 남은 옛 사본(지운 레코드 포함)을 정상 데이터처럼 내줬다(스토리지 시나리오 테스트로 발견). 조용히 틀린 데이터를 주느니 멈추는 쪽을 택했다. 순정이 이미 검사하는 플래그를 써서 순정 쪽 수정이 필요 없다. |
| 클러스터 내부 충돌 해소 | XDR ns는 `last-update-time` 고정 | 순정 기본값 `generation`이면 옛 사본을 들고 복귀한 영속 노드가 재생성된 레코드를 덮어썼다(클러스터 테스트로 발견). DC 간 LWW와 같은 기준을 쓴다. |
| 큰 레코드 | 서버 응답 예산 + in-flight 바이트 상한 | `batch-records` 개수만으로 끊으면 큰 레코드에서 응답이 한도를 넘어 전송이 멈췄다. 크기로 끊으면 레코드 크기와 무관하게 배치가 수 MiB에 머문다. |
| LST 산정 | (링 seq, 시각) 표식이 ack된 지점까지 | 보낸 레코드의 최대 LUT를 쓰면 뜨거운 키의 앞서 간 HLC가 LST를 미래로 밀었다. |
| 인증 전 연결 | 프레임 64KiB, 기한, 연결 수 상한 | 키가 없는 상대가 메모리와 스레드를 잡아 둘 수 없게 한다. 방화벽이 1차 방어이고 이것은 2차다. |
| 데몬 할당자 | glibc mmap·trim 임계값 128KiB 고정 + 주기적 `malloc_trim` | 동적 임계값은 큰 레코드를 한 번 받은 뒤 스레드별 arena가 빈 메모리를 계속 쥐게 했다(상주 180MB → 34MB). |
