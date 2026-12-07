# aerospike-ce-xdr 설계서 (구현 기준)

이 문서는 **지금 구현되어 있는 설계**를 설명한다. 대상 버전은 `VERSION` 8.1.2.5다.

- 조사 결과와 원래 개발 계획은 [`reports/에어로스파이크 엔터프라이즈 XDR 기능 분석.md`](../reports/에어로스파이크%20엔터프라이즈%20XDR%20기능%20분석.md)에 있다. 계획과 구현이 다른 점은 그 보고서의 Part D와 이 문서 13장에 정리했다.
- 빌드, 테스트, 운영, 성능은 [README](../README.md)에서 다룬다.

## 목차

1. 목표와 범위
2. 전체 구성
3. 데이터 모델
4. 병합 규칙
5. 서버 패치
6. 서버 ↔ 데몬 제어 프로토콜
7. 데몬 구조와 전송 경로
8. 데몬 ↔ 데몬 프로토콜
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
| 구조 | 서버에는 최소 패치만 넣고, 전송은 노드마다 붙는 **별도 데몬 `aerospike-ce-xdr`(C++17, 외부 의존성 없음)**이 맡는다. |
| 클러스터 | DC당 N대 클러스터를 지원한다. 노드마다 데몬 1개를 두고, 각 데몬은 자기 노드가 master인 변경만 보낸다. |
| 범위 밖 | Strong Consistency 모드, truncate와 eviction 전파, 카운터와 CDT의 동시 연산 병합(CRDT), 데몬 간 TLS |

## 2. 전체 구성

### 2.1 배치

```
 DC1 (src-id 1)                                                   DC2 (src-id 2)
┌─────────────────────────────────────────┐                     ┌─────────────────────────────────────────┐
│ node n1                                 │                     │ node m1                                 │
│  ┌───────────────┐ loopback ┌─────────┐ │   TCP :3100         │ ┌─────────┐ loopback ┌───────────────┐  │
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
- 각 데몬은 `peer` 목록에 있는 원격 DC 데몬 **하나**에 붙는다. 시작 위치는 `node_id % n`이고, 실패하면 목록의 다음 주소로 넘어간다. 원격 DC의 데몬들이 이 DC의 데몬들에 고르게 나뉘어 붙는다.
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
│  shipper (1 per peer)   ring → dedupe → READ_META → BATCH ───────┼─▶ peer
│                         recovery / scan catch-up / handoff scan  │
│  receiver               HELLO · BATCH · HEARTBEAT · STATS ◀──────┼── peer
│   └ apply pool          apply-threads workers, ordered acks      │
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
            5. BATCH ──WAN──▶ DC2 daemon (up to max-inflight-batches unacked)
DC2 daemon  6. XDR write to local asd (proxied to the master if needed)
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

## 5. 서버 패치 (`patches/ce-xdr.patch`, 15개 파일)

| 파일 | 변경 |
|---|---|
| `as/include/base/xdr_ext.h`, `as/src/base/xdr_ext.c` (신규) | 변경 링, type-5 제어 명령(6장), tomb raider, floor/tombstone 헬퍼, stamp 인코딩 |
| `as/src/transaction/rw_utils_ce.c` | bin 단위 resolve, stamp 적용, 삭제를 쓰기로 변환, HLC, void-time LWW, skew 상한, 실패 시 unwind. field 251(void-time + rec-lut) 처리 |
| `as/src/base/bin_ce.c`, `record_ce.c`, `as/src/storage/flat_ce.c` | bin tombstone 상태, cemetery 통계와 set-index 처리, src-id와 cemetery 플래그 영속화 |
| `as/src/base/record.c` | **replica 쓰기는 링에 넣지 않는다.** 레코드는 그 쓰기를 실행한 master의 데몬만 보낸다. |
| `as/src/transaction/write.c`, `read_touch.c`, `as/src/base/udf_record.c` | replace 시 기존 bin 읽기, read-touch와 UDF에서 bin LUT 고정 |
| `as/src/transaction/delete_ce.c` | XDR ns에서 batch/내부 삭제를 거부한다(floor 없는 삭제 방지). |
| `as/src/base/cfg.c`, `cfg_info.c` | `xdr { src-id }`, `conflict-resolve-writes`, `xdr-tomb-raider-period` 허용. 서버의 `dc` 컨텍스트는 거부한다. |
| `as/src/base/xdr_ce.c` | 훅을 xdr_ext에 연결한다. XDR로 들어온 쓰기는 링에 넣지 않는다(루프 방지). |
| `as/src/Makefile` | `xdr_ext.c` 빌드 |

기동 검사:
- `conflict-resolve-writes true`인 namespace가 있는데 `src-id`가 없으면 기동하지 않는다.
- XDR ns에 eviction이 설정되어 있어도 기동하지 않는다.
- XDR ns가 없으면 링도 만들지 않으므로 **stock CE와 똑같이 동작**한다.

## 6. 서버 ↔ 데몬 제어 프로토콜

- 데몬은 일반 클라이언트 프로토콜로 로컬 노드(127.0.0.1)에 연결한다.
- 제어 명령은 **type-5 메시지**의 custom field 250에 담는다. 서버는 loopback 피어가 보낸 것만 처리한다.

| 명령 | 요청 | 응답 / 의미 |
|---|---|---|
| `PULL` 1 | from-seq, max | 서버 epoch, 링 범위(oldest/start/end), `lost_upto_lut`, (digest, lut)[]. 데몬 커서가 oldest보다 뒤처졌으면 **gap**이다(7.2절). |
| `READ_META` 2 | digest[] | 레코드마다 모든 bin과 stamp, tombstone, floor, void-time, rec-lut, cemetery 플래그 |
| `SCAN` 3 | 파티션 범위, since-LUT, [masters-only], [resume digest] | `last_update > since`인 레코드의 digest. 파티션당 `CE_XDR_SCAN_MAX`(기본 20만)를 넘으면 잘라서 주고, 데몬이 마지막 digest부터 이어서 요청한다. masters-only면 이 노드가 master가 아닌 파티션은 빈 결과로 끝난다. |
| `SET_SAFE_LUT` 4 | lut | tomb raider가 이 값보다 오래된 cemetery를 회수한다. 단조 증가만 허용한다. |
| `STATUS` 5 | — | 서버 epoch, 링 next/lost/overwritten, src-id, safe-LUT, tombstone 수, 회수 수, 서버 시각, 레코드 수 |
| `CLUSTER` 6 | — | 클러스터 키, 자기 node-id, at-rest 여부, master 파티션 수, succession 노드 목록, **master 파티션 비트맵(4096비트)** |

데몬은 다음 형식의 **XDR write**로 반영을 요청한다.
- `INFO1_XDR` 비트
- op마다 8바이트 stamp(tombstone은 NULL particle)
- field 251: void-time(be32) + 원본 rec-lut(be64)

일반 쓰기처럼 proxy와 replica 복제를 거치므로, 받은 노드가 master가 아니어도 된다.

## 7. 데몬 구조와 전송 경로

### 7.1 스레드

| 구성요소 | 역할 |
|---|---|
| shipper (peer당 1) | 연결과 HELLO, PULL → digest 중복 제거 → READ_META → BATCH 전송을 맡는다. 최대 `max-inflight-batches`(16)개를 ack 없이 보내 WAN RTT를 숨긴다. heartbeat로 자기 LST와 클러스터 LST를 알린다. 복구, scan catch-up, handoff 스캔도 실행한다. |
| receiver | 연결마다 하나씩 둔다. 프레임을 해석해 배치를 **apply pool**에 넘긴다. 배치는 동시에 적용해도 LWW라 결과가 같다. ack는 연결별 acker가 순서대로 보낸다. 일시 오류는 재시도한다. |
| apply pool | `apply-threads`(32)개 워커가 각자 로컬 연결로 XDR write를 보낸다. |
| publisher (1초) | 클러스터 뷰 갱신(파티션 획득 감지), epoch 확인, 진행 기록, 클러스터 LST와 safe-LUT 계산, 알람, 떠난 노드 기록 정리, 통계 로그를 맡는다. |
| metrics | `metrics-listen`(기본 0.0.0.0:9146)에서 `GET /metrics`, `/`, `/health`를 응답하는 작은 HTTP 서버다. |

### 7.2 LST와 전송 경로

**LST**(last shipped time)는 "이 stamp보다 작은 로컬 변경은 모두 peer에 반영됐다"는 기준선이다. 링을 다 비웠으면 `now − lst-margin-ms`, 덜 비웠으면 `min(now, 배치 최대 lut) − margin`으로 올린다. margin은 링에 아직 들어오지 않은 진행 중 쓰기를 감안한 여유다.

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

## 8. 데몬 ↔ 데몬 프로토콜 (v2)

TCP :3100을 쓴다. 프레임은 `u32le 길이(type 포함) | u8 type | payload`이고 정수는 LE다.

| 프레임 | 내용 |
|---|---|
| `HELLO` | u8 프로토콜 버전(2), u8 src-id, str16 dc-name, str16 namespace, u64 node-id |
| `HELLO_ACK` | u8 src-id, str16 dc-name, u64 **클러스터 epoch**, u64 node-id. src-id가 0이거나 자기와 같으면 연결을 끊는다. |
| `BATCH` / `BATCH_ACK` | u64 batch-id, 레코드[] / batch-id, applied, lost, skipped, failed |
| `HEARTBEAT` / `HB_ACK` | 보내는 노드의 LST, 보내는 **클러스터**의 LST / 클러스터 epoch |
| `STATS` / `STATS_REPLY` | 운영용 JSON(`aerospike-ce-xdr --stats host:3100`) |
| `PAUSE` / `PAUSE_ACK` | 전송 일시정지(테스트와 운영용) |

레코드 형식:
- digest[20], u8 flags(cemetery), u32 void-time, u64 rec-lut, str8 set, str32 key
- u16 bin 수, bin마다 (str8 이름, u64 lut, u8 src, u8 tomb, u8 particle 타입, str32 값)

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
| 로컬 서버 재시작 | STATUS/PULL의 서버 epoch 변경 | 링을 신뢰하지 않고 LST부터 복구한다. |
| 링 overflow | 커서 < oldest | LST부터 SCAN으로 메운다. |
| 노드 장애, migration | CLUSTER 비트맵 | 9.4절의 handoff 스캔 |
| 데몬이 없는 노드 | `nodes_reporting < cluster_size` | 클러스터 LST를 모르는 것으로 보고 회수를 멈춘다(`CeXdrNodeNotReporting`). |
| 원격 클러스터 데이터 유실 | HELLO_ACK/HB_ACK epoch 변경 | LST를 0으로 되돌리고 `resync_all`로 전량 재전송한다. |
| 시계 오차 | 로컬 쓰기 skew 상한(60초) | NTP가 전제다. 오차만큼 "최신"의 판정이 흔들린다. |

## 12. 배포, 패키지, 버전

### 12.1 패키지와 설치되는 것

```
aerospike-ce-xdr-server-8.1.2.5-1-<distro>        aerospike-ce-xdr-8.1.2.5-1-<distro>
 ├ /usr/bin/asd (patched), asd-coldstart           ├ /usr/bin/aerospike-ce-xdr
 ├ /usr/lib/systemd/system/aerospike.service       ├ /usr/lib/systemd/system/aerospike-ce-xdr.service
 ├ /etc/aerospike/aerospike.conf        (conffile) │    (DynamicUser, After=aerospike.service, not enabled)
 ├ /etc/sysconfig/aerospike             (conffile) ├ /etc/aerospike-ce-xdr/aerospike-ce-xdr.conf (conffile)
 │    CE_XDR_RING_ENTRIES / CE_XDR_SCAN_MAX         └ /usr/share/doc/aerospike-ce-xdr/{README.md, monitoring/}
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
- 같은 서버에서 XDR만 고친 재릴리스는 `8.1.2.5-2`처럼 리비전을 붙인다.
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

## 13. 설계 결정 기록

| 결정 | 선택 | 이유 |
|---|---|---|
| 전송 위치 | 별도 데몬(EE는 asd 내부) | 사용자 요구사항이다. 서버 패치를 작게 유지해 CE 버전을 따라가기 쉽고, WAN 장애가 asd에 번지지 않는다. 데몬은 서버를 멈추지 않고 교체할 수 있다. |
| 데몬 언어 | C++17, 외부 의존성 없음 | 사용자 결정. 공개 클라이언트가 op stamp를 지원하지 않아 자체 와이어 코덱이 필요하다. |
| 충돌 해결 단위 | bin, (LUT, src-id) LWW | 사용자 요구(동시 수정 보존, 최신 우선). EE bin convergence와 같은 의미론이다. |
| LUT | HLC, 거부 없음(+60초 skew 상한) | 관측한 값 위의 로컬 쓰기는 인과적으로 나중이므로 이기는 것이 맞다. 애플리케이션에 재시도 로직이 필요 없다. |
| 삭제 | 모든 삭제를 floor + cemetery로, 양방향 safe point 이후에만 회수 | "삭제 최대한 보장". 늦게 도착한 옛 쓰기에 의한 부활을 원리적으로 막는다. |
| void-time | 레코드 LUT LWW(동률만 max-merge) | 처음 계획은 max-merge였다. TTL 단축이 전파되지 않는 문제가 장시간 단절 테스트에서 드러나 바꿨다. |
| XDR 적용 LUT | 원본 rec-lut 유지 | 적용 시각을 쓰면 클러스터에서 TTL LWW 비교가 전송 지연에 좌우됐다(flaky 테스트로 발견). |
| 링 | namespace당 1개, master만, 메모리 | replica 링과 인계 판정(`lost_upto_lut ≤ LST`) 대신 "인계 = floor부터 스캔"으로 단순화했다. 정확성은 SCAN이 보장한다. |
| 진행 저장소 | 같은 ns의 예약 set `_ce_xdr` | 복제와 내구성을 공짜로 얻고, CE의 namespace 2개 제한을 쓰지 않는다. SMD는 쓰지 않는다. |
| 클러스터 epoch | `_ce_xdr`의 create-only 무작위 값 | 노드 epoch을 쓰면 원격 노드 하나가 재시작할 때마다 전량 재전송이 일어났다. |
| 메트릭 포트 | 9146 | 공식 aerospike-prometheus-exporter(9145)와 충돌하지 않게 했다. |
| 버전 | CE 버전 하나(`VERSION`) | 릴리스 버전을 따로 두면 헷갈린다(사용자 결정). |
| 서버 패키지 이름 | `aerospike-ce-xdr-server`(stock 대체) | stock 업그레이드가 패치 서버를 조용히 덮어쓰지 못하게 했다. |
