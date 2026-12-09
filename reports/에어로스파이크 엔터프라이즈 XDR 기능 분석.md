# CE 위에 bin 단위 양방향 XDR 다시 세우기

> **문서 상태 (2026-12-07 갱신)**
> - Part A~C는 구현 **전**에 쓴 조사와 개발 계획이다. 당시 이름과 가정이 그대로 남아 있다. 예를 들어 데몬은 `asxdrd`, 예약 set은 `_asxdr`로 적혀 있다.
> - 실제 구현 이름은 `aerospike-ce-xdr`와 `_ce_xdr`이다. 구현된 설계는 [`docs/DESIGN.ko.md`](../docs/DESIGN.ko.md)가 기준이다.
> - 계획과 구현이 달라진 점은 **Part D**에 정리했다.

Aerospike EE XDR(5.0 이후)은 생각보다 단순한 세 가지 장치로 이루어져 있다. 첫째, 쓰기마다 **(DC × namespace × partition) 인메모리 큐에 digest+LUT(엔트리당 25바이트)만** 넣는다. 둘째, **partition별 LST(Last Ship Time) 워터마크**를 SMD에 영속화하고 "LUT > LST인 레코드는 ship 후보"라는 불변식으로 큐 overflow, 재기동, rewind를 모두 **primary index 스캔(recovery)**으로 흡수한다. 셋째, 레코드를 **ship 시점에 로컬에서 다시 읽어** 원격 master에 일반 client write 모양(`AS_MSG_INFO1_XDR` 비트 + LUT 필드 14 + op별 `has_lut` 8바이트)으로 보낸다 ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/)). 양방향 충돌은 5.4 이후의 bin convergence가 처리한다. 이것은 **(bin LUT ms, src-id) 사전식 LWW**이며, 삭제 수렴은 **durable delete가 남기는 bin cemetery**에서만 보장된다. 공식 문서도 bin convergence가 "최종 상태 수렴만 보장하고 중간 업데이트는 잃을 수 있다"고 명시한다 ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence), [Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/)). CE 8.1.2.5 소스(`36bd2daa`)에는 이 기능의 **골격이 거의 모두 남아 있다.** 훅 호출부, bin LUT/src-id 필드, flat 포맷 플래그, tombstone을 인지하는 공용 코드가 있고, 비어 있는 것은 `*_ce.c` 스텁 구현과 shipping 엔진뿐이다. 따라서 권고 경로는 다음과 같다. 서버에는 (1) bin 메타데이터 영속화와 병합 규칙, (2) 모든 삭제를 record tombstone(cemetery)으로 바꾸는 경로와 tomb raider, (3) partition별 변경 ring과 pull API, (4) 메타데이터 포함 read/scan 응답을 패치한다. shipping, LST, recovery, WAN 전송, TLS, 압축은 노드별 사이드카 데몬 `asxdrd`에 둔다. 이전 설계 초안과 비교해 EE 분석으로 바뀐 점은 네 가지다. 삭제 훅은 `drop_master`에 새로 두지 않고 기존 `convert_to_write` 훅으로 삭제를 write로 바꿔 처리한다. tombstone GC 조건에는 "내가 보낸 것"뿐 아니라 "**상대 DC가 나에게 보낼 것**의 워터마크"까지 넣어야 한다. 변경 ring은 prole에서도 유지해야 한다. LST 저장소는 CE의 namespace 2개 제한(`AS_NAMESPACE_SZ 2`)을 감안해 별도 namespace가 아니라 예약 set에 두는 편이 낫다. generation을 DC 간에 같게 만들 수 없다는 이전 결론은 EE도 같다. EE도 generation은 DC마다 독립이고 XDR write가 목적지에서 generation을 로컬로 증가시킨다 ([Forum](https://discuss.aerospike.com/t/how-generation-field-gets-updated-when-xdr-is-replicating-the-record/6837)).

> 표기: **[문서]** 공식 문서·블로그·릴리스 노트로 확인한 사실, **[CE 소스]** 로컬 CE 8.1.2.5 소스(`/home/docker_work/aerospike_xdr/temps/aerospike-server`, HEAD `36bd2daa "Publish CE v8.1.2.5 to master"`)로 확인한 사실, **[추론]** 근거로부터의 해석, **[미확인]** 공개 자료로 확인할 수 없는 부분. 노트 일부에 적힌 7.2.0.19/8.2.0.1은 태그를 잘못 읽은 것이며, 이 보고서는 8.1.2.5를 기준으로 한다. 소스 경로는 저장소 루트 기준 상대 경로다.

---

## Part A. EE XDR 해부: digest+LUT 큐, LST 워터마크, ship 시점 읽기

### A1. 아키텍처 개관: master만 ship하고 prole도 큐를 유지한다

5.0에서 XDR은 디스크 digest log(레코드당 90바이트 이상, 노드 간 교환 빈번)를 버리고 LUT 기반 설계로 재작성되었다. `xdr-digestlog-path`, `enable-xdr` 같은 4.x 파라미터도 이때 제거되었다 **[문서]** ([5.0 upgrade](https://aerospike.com/docs/database/advanced/special-upgrades/500-upgrade/), [Aerospike 5 blog](https://www.aerospike.com/blog/aerospike-database-5-multi-site-clustering-and-cross-datacenter-replication)). 현재 구조는 노드 안에서 끝난다. 각 노드는 **목적지 DC마다 전용 DC thread**를 갖고, 이 스레드가 `period-ms`(기본 100ms)마다 그 노드가 가진 모든 partition의 transaction queue와 retry queue를 순회해 처리할 엔트리를 service thread에 넘긴다. service thread는 레코드를 로컬에서 읽어(평상시 `post-write-cache` 적중) 원격 partition master로 보내고 응답을 기다린다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [5.0 blog](https://aerospike.com/blog/enabling-global-data-architecture-whats-new-in-xdr-5-0), [ops FAQ](https://aerospike.com/docs/database/reference/faq/ops-xdr/)). DC마다 자료구조, 설정, 통계가 분리되어 있어 링크 하나가 끊겨도 다른 DC로의 전송에는 영향이 없다 **[문서]** ([5.0 blog](https://aerospike.com/blog/enabling-global-data-architecture-whats-new-in-xdr-5-0)). 6.1/6.4에서는 recovery/rewind와 일반 ship 요청을 partition affinity로 service thread에 분산해 처리량을 크게 올렸다(AER-6565, AER-6633) **[문서]** ([6.1](https://aerospike.com/docs/database/release/6-1), [6.4](https://aerospike.com/docs/database/release/6-4)).

ship은 **partition master만** 한다. replica write도 추적되기 때문에 master가 죽으면 승격된 replica가 "실패한 master가 멈춘 지점부터" 이어서 보낸다 **[문서]** ([Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/)). CE 소스도 같은 구조를 보여 준다. `record.c`는 replica write(`VIA_REPLICATION`)를 적용할 때 `as_xdr_submit`을 호출하고, conflict resolution에서 동률이 나와도 "migration이 replica write를 앞질렀을 경우"에 대비해 submit한다. 반면 **migration으로 들어온 레코드는 submit하지 않는다** **[CE 소스]** (`as/src/base/record.c:242, 349`). `as.c`의 기동 순서도 눈여겨볼 만하다. `as_xdr_init()`이 영속된 LST를 로드하고, `as_xdr_start()`는 "다른 노드와 조인하기 전에" 시작한다 **[CE 소스]**. 이 순서는 재구현에서도 지켜야 할 제약이다. 클러스터에 붙기 전에 ring이 준비되어 있어야 조인 직후의 replica write를 놓치지 않는다.

### A2. 변경 추적, 큐, LST, recovery: 하나의 불변식으로 모든 경로를 덮는다

**큐.** 큐는 (DC, namespace, partition) 조합마다 하나씩 있는 인메모리 큐다. 엔트리는 레코드의 **digest와 LUT(25바이트)**로 구성된다. 상한은 `transaction-queue-limit`(기본 16384, 1024~1048576, 2의 거듭제곱)으로 정한다. `hot-key-ms`(기본 100ms) 안에 같은 digest가 다시 들어오면 큐에 넣지 않는다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [ops FAQ](https://aerospike.com/docs/database/reference/faq/ops-xdr/)). DC가 아직 연결되지 않은 상태에서도 큐 적재는 진행된다 **[문서]**. CE의 훅 계약은 다음과 같다. 쓰기 경로가 레코드 락을 잡은 채 `as_xdr_get_submit_info(r, prev_lut, &info)`로 `{keyd, lut, prev_lut, set_id, xdr_write, xdr_tombstone, xdr_nsup_tombstone}`를 채우고, **락을 푼 뒤** `as_xdr_submit(ns, &info)`를 호출한다. 호출 지점은 `write.c:926`, `udf.c:972`, `read_touch.c:493`, `record.c:242/349`이다. 전체 drop(`write_is_full_drop`)과 `delete.c`의 `drop_master`에는 submit이 없다 **[CE 소스]**. 엔트리 비트 레이아웃과 락 구조는 **[미확인]**이다. `prev_lut`는 hot-key 판정용으로 보인다 **[추론]**.

**LST.** LST는 partition 단위 워터마크다. 공식 정의는 "partition LST보다 LUT가 큰 레코드는 ship 후보"이다. LST는 노드 간에 공유되고 **SMD에 영속화**된다. namespace를 DC에 add하면 rewind 여부와 관계없이 새 LST가 설정되고, XDR은 LST보다 오래된 레코드를 보내지 않는다 **[문서]** ([Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/), [Dynamic XDR](https://aerospike.com/docs/database/manage/xdr/dynamic-xdr)). recovery 중에는 LST가 전진하지 않는다. 데이터 보유 노드가 하나도 없게 된 partition은 SMD의 global LST를 기준으로 recovery한다 **[문서, KB 검색 요약]** ([KB](https://support.aerospike.com/hc/en-us/articles/49939399219355-FAQ-Can-migration-trigger-XDR-recovery)). `xdr-dc-state`의 컬럼명은 `namespace:partition:role:state:safe_lst:first_trans_lut:trans_q:retry_q:windows:in_progress`이다 **[문서]** ([AER-6898](https://aerospike.com/docs/database/advanced/special-upgrades/xdr-stack-overflow-upgrade)). 이름으로 보아 partition LST는 "큐·retry·in-flight 중 가장 오래된 미완료 LUT 직전"으로 계산되는 low-watermark로 보이고, `first_trans_lut`는 큐 head의 LUT로 보인다 **[추론]**. per-partition LST를 SMD에 얼마나 자주 쓰는지, 노드 간에 어떻게 교환하는지는 **[미확인]**이다. SMD 저장을 throttle한다는 사실(5.3, AER-6319)만 공개되어 있다 ([Archive](https://aerospike.com/docs/archived/aerospike-release-notes.html)).

**Recovery.** recovery를 일으키는 조건은 세 가지다. (a) 큐 overflow, (b) rewind 또는 namespace add, (c) master 인계 시 큐를 신뢰할 수 없는 경우다. (c)의 판정 규칙은 공개되어 있다. "**partition LST가 큐 첫 원소의 LUT보다 새로우면 큐를 신뢰**하고, 아니면 recovery를 예약한다." 쓰기가 없어 큐가 비어 있으면 migration 완료 후 recovery가 예약된다 **[문서, KB 요약]** ([KB](https://support.aerospike.com/hc/en-us/articles/49939399219355-FAQ-Can-migration-trigger-XDR-recovery)). recovery는 큐를 버리고 primary index를 스캔해 `LUT > LST`인 레코드를 ship하는 모드이고, 따라잡으면 큐 모드로 돌아간다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/)). 실행 방식은 두 가지다. interleaved 방식(기본)은 DC당 스레드 하나가 여러 partition을 번갈아 처리하고, `max-recoveries-interleaved`(5.5)로 동시 partition 수를 제한한다. parallel 방식(8.1.1, `recovery-threads` 1~32)은 스레드 하나가 partition 하나를 끝까지 전담한다. 두 설정은 상호 배타다 **[문서]** ([Dynamic XDR](https://aerospike.com/docs/database/manage/xdr/dynamic-xdr)). recovery 중에는 스토리지 read가 발생해 IO가 튄다 **[문서]** ([ops FAQ](https://aerospike.com/docs/database/reference/faq/ops-xdr/)). 정상 모드에서 partition당 in-progress 예상 최대치는 **50**이고, recovery 시 in-flight는 최대 **1,000**이다 **[문서]** ([AER-6898](https://aerospike.com/docs/database/advanced/special-upgrades/xdr-stack-overflow-upgrade)). 스캔 상한 시각과 청크 크기는 **[미확인]**이다.

이 설계가 주는 교훈은 분명하다. **큐는 최적화일 뿐이고, 정확성은 "LUT > LST 스캔"이 보장한다.** 큐를 잃는 상황(overflow, 재기동, 인계)은 모두 같은 recovery 경로로 수렴하므로 at-least-once가 자연스럽게 성립한다. 재구현도 같은 구조를 따라야 한다. ring은 잃어도 되고, LST와 메타데이터 스캔은 정확해야 한다.

### A3. Shipping 파이프라인: 읽기 시점 전송, 3분류 응답, 클라이언트형 tender

목적지 응답은 세 가지로 분류된다. 성공, 일시 오류(key busy, device overload 등, retry queue로 감), 영구 오류(record too big 등, `abandoned`)다. 로컬 read 시 레코드가 없으면 `not_found`, 규칙으로 걸러지면 `filtered_out`으로 완료 처리한다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/)). 연결 리셋(timeout 10초, 네트워크, 목적지 재시작)은 파이프라인 구조 때문에 `retry_conn_reset`이 한꺼번에 늘어난다 **[문서]** ([Metrics](https://aerospike.com/docs/database/reference/metrics)). 큐에는 digest만 있고 내용은 ship 시점에 읽기 때문에 **같은 키의 여러 수정은 최신 버전 1회로 합쳐진다**(`ship-versions-policy latest`) **[문서]**. `delay-ms`(0~5000, ≤ `hot-key-ms`)는 LUT가 delay 이내인 레코드를 이번 회차에서 건너뛰게 한다. hot key가 초당 수십 번 갱신되면 DC thread가 굶어 LST가 전진하지 못하고 lag가 생긴다 **[문서, KB 요약]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [KB](https://support.aerospike.com/hc/en-us/articles/51913879432731-How-does-a-Hot-Key-cause-XDR-Lag)). TTL은 **남은 TTL**로 보내므로 양쪽 만료 시각이 대략 일치한다 **[문서]**. 처리량은 `max-throughput`(DC×ns, 기본 100000 rec/s, 100 단위, 0이면 정지)으로 제한한다. 압축은 DC마다 독립 zlib 스트림이며 `compression-threshold`(6.0+, 최소 128B)를 적용한다 **[문서]** ([Config ref](https://aerospike.com/docs/database/reference/config)).

원격 연결은 seed(`node-address-port`, TLS는 `host:port:tls_name`)에서 시작한다. `retry_no_node`("목적지 master를 결정할 수 없음")와 `nodes` 메트릭, `invalid partition count`(4096이 아님)와 `invalid peers or partition generation` 로그가 존재한다는 점에서, EE는 **클라이언트와 같은 tender**(peers, partition map 조회)로 각 레코드를 원격 master에 직접 보낸다 **[문서 로그, 추론]** ([Logs](https://aerospike.com/docs/database/reference/logs)). 소스가 목적지 노드 전체에 닿지 못하는 환경(K8s 등)에는 XDR Proxy가 필요하다 **[문서]**. tend 주기, 연결 풀, 요청 timeout 설정은 공개되지 않았다 **[미확인]**. CE 쪽에서는 XDR 네트워크 IO가 service thread의 epoll 루프에 통합되어 있고(`service.c`의 `as_xdr_init_poll`, `as_xdr_io_event`, `as_xdr_timer_event`), 로컬 읽기는 `PROTO_TYPE_INTERNAL_XDR(5)` 내부 트랜잭션으로 tsvc에 들어가 `as_xdr_read(tr)`가 처리한다(`thr_tsvc.c:121`) **[CE 소스]**.

### A4. 설정 파라미터 전수: xdr 1, dc 10, dc.namespace 22, namespace 7

CE 파서(`as/src/base/cfg.c`)가 인식하는 XDR 토큰은 공식 config reference의 활성 항목과 1:1로 일치한다 **[CE 소스 + 문서]** ([Config ref](https://aerospike.com/docs/database/reference/config)). 다만 CE에서는 `xdr {` 컨텍스트에 들어가는 순간 `cfg_enterprise_only()`가 호출되어 기동이 중단된다 **[CE 소스]** (`cfg.c`의 `CASE_XDR_BEGIN`).

| 컨텍스트 | 파라미터 (기본값, 범위, 도입) |
|---|---|
| `xdr` | `src-id`(0, 문서 0~255 / 파서 1~255, 5.4), `dc <name>{}`(최대 64개, 이름 31B), `trace-sample`(문서에 없음, dynamic-only 디버그) |
| `xdr.dc` | `auth-mode`(none; internal/external/external-insecure/pki), `auth-password-file`(file:/env:/env-b64:/vault:/secrets:), `auth-user`(≤64), `connector`(false), `max-recoveries-interleaved`(0, 5.5), `node-address-port`(seed 최대 128), `period-ms`(100, 5~1000, 5.1), `recovery-threads`(1, 1~32, 8.1.1), `tls-name`, `use-alternate-access-address`(false) |
| `xdr.dc.namespace` | `bin-policy`(all/no-bins/only-changed/changed-and-specified/changed-or-specified, 5.2), `compression-level`(1, 1~9), `compression-threshold`(128, 6.0), `delay-ms`(0, ≤hot-key-ms), `enable-compression`(false), `forward`(false), `hot-key-ms`(100, 0~5000), `ignore-bin`, `ignore-expunges`(false), `ignore-set`, `max-throughput`(100000, 100 단위), `remote-namespace`(5.2, 8.1부터 N:1 매핑), `sc-replication-wait-ms`(100, 5~1000), `ship-bin`, `ship-bin-luts`(false, 5.4), `ship-nsup-deletes`(false), `ship-only-specified-sets`(false), `ship-set`, `ship-versions-interval`(60s, 1~3600, 7.2), `ship-versions-policy`(latest/interval/all, 7.2), `transaction-queue-limit`(16384), `write-policy`(auto/update/replace, 5.1) |
| `namespace` (XDR 관련) | `conflict-resolution-policy`(generation/last-update-time; 클러스터 내부용), `conflict-resolve-writes`(false, 5.4), `reject-xdr-writes`, `reject-non-xdr-writes`(error 22, `fail_xdr_forbidden`), `xdr-bin-tombstone-ttl`(86400s, 5.3부터), `xdr-tomb-raider-period`(120s), `xdr-tomb-raider-threads`(1, 1~128) |

출처: [Config ref](https://aerospike.com/docs/database/reference/config), [Dynamic XDR](https://aerospike.com/docs/database/manage/xdr/dynamic-xdr), [Logs](https://aerospike.com/docs/database/reference/logs). 제거된 항목은 `max-used-service-threads`(5.3→6.4)와 `ship-only-specified-bins`(5.0→5.2), 4.x의 `xdr-digestlog-*`, `datacenter`, `dc-*`, `forward-xdr-writes` 등이다. CE에서도 `reject-xdr-writes`와 `reject-non-xdr-writes`는 enterprise 검사 없이 파싱되고 실제로 동작한다(`rw_utils.c`의 `xdr_allows_write`). 반면 `conflict-resolve-writes`와 `xdr-bin-tombstone-ttl`은 거부된다 **[CE 소스]**. 다중값 파라미터(`ship-set` 등)를 동적으로 제거하는 문법은 공식 예시가 없다 **[미확인]**.

### A5. Info 명령과 동적 관리: 6종 명령과 `action=` 문법

5.0 이후 XDR info 명령은 6종이다. `get-config:context=xdr[;dc=..[;namespace=..]]`, `set-config:context=xdr;dc=..[;namespace=..];<param>=..|action=create|delete|add|remove`, `get-stats:context=xdr;dc=..[;namespace=..]`, `xdr-dc-state:dc=..;namespace=..`, `xdr-get-filter:dc=..;namespace=..[;b64=]`, `xdr-set-filter:dc=..;namespace=..;exp=<b64>|null`이 그것이다. 7.2에서 `ns=`가 `namespace=`로 바뀌었고, 8.1에서 `statistics/xdr`이 deprecated되었다 **[문서]** ([Info ref](https://aerospike.com/docs/database/reference/info), [7.2](https://aerospike.com/docs/database/release/7-2), [8.1.0](https://aerospike.com/docs/database/release/8-1-0)). 4.x의 `dcs`, `dc/<DC>`, `get-dc-config`, `xdr-command:skip-outstanding|...`는 5.0에서 제거되었다. asadm은 `manage config xdr ...`(tools 6.0+), `show config xdr`, `show statistics xdr`, `info xdr`를 제공한다 **[문서]**.

운영상 눈여겨볼 순서 제약이 몇 가지 있다. `tls-name`은 TLS seed를 추가하기 **전에** 설정해야 한다. auth 관련 값은 DC가 연결 해제된 상태에서만 바꿀 수 있다. namespace remove는 큐를 버리므로 그 뒤의 rewind 창이 lag보다 짧으면 레코드가 누락된다. remove 직후 add는 `previous processing pending`으로 거부될 수 있다. 무엇보다 **XDR이 없던 클러스터의 설정 파일에 namespace 연결을 먼저 넣고 재기동하면 LST가 없어 `rewind all`과 같은 전체 전송이 일어난다** **[문서]** ([Dynamic XDR](https://aerospike.com/docs/database/manage/xdr/dynamic-xdr)). 기본 rewind는 XDR이 쓴 레코드(xdr-write)를 건너뛰고, 포함하려면 일시적으로 `forward=true`를 켠다 **[문서]**. 권한은 `set-config`가 sys-admin, `xdr-set-filter`가 전용 perm(`PERM_XDR_SET_FILTER`)이고, `xdr-dc-state`와 `xdr-get-filter`는 권한이 필요 없으며 `ee_only=true`이다 **[CE 소스: `thr_info.c`]**. expression 필터(5.3)는 DC×ns 단위로 레코드를 ship할지만 결정하고 SMD로 배포된다. tombstone에서는 bin 검사식이 false가 되므로 삭제까지 보내려면 `or is_tombstone()`을 명시해야 한다 **[문서]** ([Filters](https://aerospike.com/docs/database/manage/xdr/filters/)).

### A6. 양방향 충돌 해결: bin convergence는 (bin LUT, src-id) 사전식 LWW다

**bin convergence가 없으면 충돌 해결도 없다.** Aerospike 측 답변은 "XDR을 목적지의 다른 클라이언트처럼 생각하라. 충돌 해결을 하지 않고 마지막에 적용된 것이 이긴다"였다 **[문서/포럼]** ([Forum](https://discuss.aerospike.com/t/how-generation-field-gets-updated-when-xdr-is-replicating-the-record/6837)). 5.5 블로그는 이 상태를 "영구적 split-brain"이라고 부른다. 교차 도착한 두 쓰기가 양쪽에 서로 다른 값을 남긴 채 다음 쓰기까지 유지된다는 뜻이다 **[문서]** ([5.5 blog](https://aerospike.com/blog/aerospike-database-5-5-xdr-convergence)). namespace의 `conflict-resolution-policy`는 클러스터 내부의 migration/duplicate resolution용이며 XDR 충돌과는 관계가 없다 **[문서]** ([Config ref](https://aerospike.com/docs/database/reference/config)).

**bin convergence**(5.4.0, AER-6299. 블로그는 5.5로 소개하며 durable delete 지원은 5.5)를 쓰려면 네 가지가 필요하다. 수신 namespace의 `conflict-resolve-writes true`, DC마다 고유하고 0이 아닌 `src-id`, 송신 측 `ship-bin-luts true`, 그리고 changed 계열 `bin-policy`다 **[문서]** ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence)). 규칙은 "**bin LUT(ms)가 늦은 쪽이 이기고, 같으면 src-id가 큰 쪽이 이긴다**"이다 **[문서]**. 실패 의미론은 비대칭이다. XDR write는 **bin 하나라도 이기면 성공**을 반환하고, 일부 또는 전부 진 경우 `fail_xdr_lost_conflict`가 증가한다. timeout 후 재전송된 동일 쓰기도 "would fail"로 집계된다. 따라서 동률이면 수신 측이 이기며, 재전송은 멱등이다 **[문서 + 추론]** ([Metrics](https://aerospike.com/docs/database/reference/metrics#namespace__fail_xdr_lost_conflict), [Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/)). 로컬 client write는 건드리는 bin 중 하나라도 LUT가 쓰기 시각보다 미래이면 **전체가 error 28(`AS_ERR_LOST_CONFLICT`)로 거부된다**. 문서 표현은 "bin-level LUT가 과거로 갈 수 없다"이고, 원인은 DC 간 clock skew 또는 XDR write와의 race다 **[문서]** ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence), [Error codes](https://aerospike.com/docs/database/reference/error-codes)). LUT는 노드 wall clock(ms)이고 NTP를 전제로 한다. HLC는 문서 어디에도 없다. 시계가 느린 DC는 동률이 아닌 경쟁에서 항상 진다 **[문서]** ([5.5 blog](https://aerospike.com/blog/aerospike-database-5-5-xdr-convergence)).

비용과 제약도 있다. bin마다 6바이트(LUT 40bit, xdr-write 플래그, spare)와 src-id 1바이트가 추가되며, `conflict-resolve-writes`를 켜면 **namespace 전체 레코드**에 적용된다. **record replace는 금지된다.** replace하면 사라진 bin의 LUT가 없어져 수렴할 수 없기 때문이며, 대안은 `operate`의 delete-all(모든 bin을 LUT 있는 tombstone으로 바꿈) 후 쓰기다. `single-bin`과 connector에는 적용되지 않는다. 8.1.0 전에는 bin이 수백 개를 넘으면 성능 저하가 있었다 **[문서]** ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence), [Bin policy](https://aerospike.com/docs/database/manage/xdr/bin-policy), [Capacity](https://aerospike.com/docs/database/manage/planning/capacity)). **forward와 convergence는 함께 쓸 수 없다.** forward된 쓰기는 목적지 DC의 LST보다 오래된 bin LUT를 실어 오므로 changed-bin 선별에서 빠지기 때문이다 **[문서]**. 그래서 3개 이상 DC는 full mesh여야 한다 ([Static XDR](https://aerospike.com/docs/database/manage/xdr/static-xdr)). 루프 방지는 `forward=false`(기본)와 레코드·bin의 `xdr_write` 표식으로 이루어진다. 문서에 bin 단위 xdr-write 플래그가 명시되어 있다. **src-id는 루프 방지가 아니라 동률 처리용**이다 **[문서]** ([Bin policy](https://aerospike.com/docs/database/manage/xdr/bin-policy), [Config ref](https://aerospike.com/docs/database/reference/config#xdr__forward)).

CE 소스에서 확인되는 EE 훅 지점은 다음과 같다. `write_master_bin_ops_loop()`는 `msg_lut = as_transaction_xdr_lut(tr)`(INFO1_XDR 비트와 field 14가 모두 있을 때만 값이 나옴)로 시작해 `forbid_resolve()`, op별 `resolve_bin(rd, op, msg_lut, n_ops, &n_won, &result)`, `write_resolved_bin()`, `delete_bin()`을 호출한다. CE에서는 이들이 모두 "항상 승리" 또는 no-op 스텁이다(`as/src/transaction/rw_utils_ce.c:192~230`). `prepare_bin_metadata()`는 `rd->bin_luts=false`로 bin LUT를 지운다(`rw_utils_ce.c:137`). `forbid_replace()`는 항상 false다(`:131`) **[CE 소스]**. 공용 `flat.c`는 `BIN_HAS_LUT`의 pack/unpack을 이미 구현하고 있고(`flat.c:276~316, 552~562`), src-id와 xdr-write의 직렬화만 `flat_ce.c:167~195`에서 스텁이다 **[CE 소스]**. 수신 측에서 per-op LUT를 실제로 쓰는 코드는 CE에 없다(`as_msg_op_get_lut()`는 swap에만 쓰임) **[CE 소스]**.

### A7. 삭제와 tombstone: 수렴이 보장되는 삭제는 durable delete뿐이다

EE의 삭제는 네 종류로 나뉜다. **(1) durable delete**: 항상 ship된다. convergence namespace에서는 "**모든 bin을 지우는 write로 변환**"되어 bin cemetery를 남긴다. cemetery는 레코드 tombstone에 bin별 LUT와 src-id를 붙인 것이다. 이후 로컬 쓰기든 XDR 쓰기든 이 (LUT, src-id)보다 새로워야 성공한다. 메트릭상으로는 delete가 아니라 `client_write_success`로 집계된다 **[문서]** ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence)). **(2) 비 durable 클라이언트 삭제(expunge)**: `ignore-expunges`를 모든 DC에서 켜지 않는 한 bin 없는 **XDR tombstone**을 남긴다. XDR tombstone은 모든 DC로 ship된 뒤 별도의 xdr tomb raider(`xdr-tomb-raider-period` 120s)가 지운다. 따라서 **충돌 판정용 메타데이터로 남지 않는다** **[문서]** ([Durable deletes](https://aerospike.com/docs/database/learn/architecture/durable-deletes)). **(3) NSUP 만료와 eviction**: `ship-nsup-deletes`를 하나의 DC라도 켜야 XDR tombstone이 생기고 ship된다(digest, set, 저장된 user key 포함). 만료나 evict된 레코드가 tombstone화 전에 다시 쓰이면 index 원소가 재사용되어 삭제가 ship되지 않는다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [comp-fwd-deletes](https://aerospike.com/docs/database/manage/xdr/comp-fwd-deletes)). **(4) truncate**: **ship되지 않는다** **[문서]** ([Config ref](https://aerospike.com/docs/database/reference/config)).

일반 tomb raider는 네 조건을 모두 만족하는 tombstone만 제거한다. 디스크에 이전 copy가 없을 것, LUT < now − `tomb-raider-eligible-age`(기본 1일)일 것, incoming migration이 없을 것, **XDR로 ship이 완료되었을 것**이다. 동작은 index 순회로 cenotaph를 표시하고, 디스크를 스캔해 살아있는 이전 copy가 있으면 표시를 해제한 뒤, 남은 것을 제거하는 방식이다 **[문서]** ([Durable deletes](https://aerospike.com/docs/database/learn/architecture/durable-deletes)). convergence 문서는 eligible-age를 "잠재적 충돌 창 + 예상 lag보다 크게" 잡으라고 권한다 **[문서]**. live 레코드 안의 bin tombstone은 `xdr-bin-tombstone-ttl`(1일)이 지난 뒤 **다음 쓰기 때** 정리된다 **[문서]**. 여기서 EE 설계의 틈이 드러난다. **들어오는 쪽 lag는 시간(age)으로만 보호된다.** tombstone이 정리된 뒤 오래된 쓰기가 늦게 도착하면 부활한다 **[추론]**. 또 cemetery에 없던 새 bin을 가진 늦은 쓰기가 어떻게 판정되는지는 문서에 없다 **[미확인]**.

CE의 현재 상태는 다음과 같다. `validate_delete_durability()`는 durable delete를 **`AS_ERR_ENTERPRISE_ONLY`(25)로 거부**한다. `delete_master()`는 index에서 즉시 제거하고(`delete_ce.c:51`, `delete.c:519 drop_master`), `as_record_is_live()`는 항상 true다(`record_ce.c:89`). `as_bin_is_tombstone()`은 항상 false이고(`bin_ce.c:64`), tomb raider 기동 함수는 스텁이다(`drv_ssd_ce.c:169`, `drv_mem_ce.c:64`) **[CE 소스]**. 그런데 **공용 코드는 이미 tombstone을 인지한다.** `as_record_is_live`, `as_bin_is_tombstone`, `as_record_is_binless`를 호출하는 곳이 `write.c` 6곳, `nsup.c` 5곳, `query.c` 4곳, `particle.c` 4곳, `udf.c` 3곳, `read.c`, `drv_ssd.c`, `set_index.c`, `populate.c` 각 2곳 등이다. 레코드 삭제를 write로 바꾸는 `convert_to_write()` 훅도 `thr_tsvc.c:296`에 이미 연결되어 있다 **[CE 소스]**. CE에 tombstone을 도입하는 작업은 "공용 코드 재작성"이 아니라 대부분 "`*_ce.c` 스텁 채우기"라는 뜻이다.

### A8. 장애, rewind, master 인계: 큐는 잃어도 LST가 복구한다

링크나 원격 클러스터에 장애가 나면 해당 DC로의 전송만 멈추고, 복구되면 보류분과 신규분을 모두 따라잡는다. 5.0+에는 4.x의 `dc_state`(CLUSTER_UP/DOWN) 같은 상태 메트릭이 없으며, `nodes=0`이 사실상의 down 지표다 **[문서]** ([Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/), [Metrics](https://aerospike.com/docs/database/reference/metrics)). 변경은 primary index의 LUT로 보존되므로 이론적으로 **장애 지속 시간에 상한이 없다.** 대신 recovery 스캔 비용과 tombstone 누적이 실질적인 상한이 된다 **[추론]**. rewind 동작은 이렇게 해석된다. `rewind=N`이면 LST = now−N, `all`이면 LST = 0이고 모든 partition을 recovery 상태로 둔다 **[추론, 문서 문구의 결합]**. 업그레이드 시 공식 안전 절차는 다음과 같다. 시각을 기록하고, 모든 namespace를 remove해 retry queue를 drain하고, `xdr-dc-state`로 정지를 확인한 뒤, 롤링 업그레이드를 하고, 기록 시각 이전까지 rewind하며 re-add한다(AER-6898) **[문서]** ([AER-6898](https://aerospike.com/docs/database/advanced/special-upgrades/xdr-stack-overflow-upgrade)). AER-6898 자체는 재구현에 중요한 사례다. 이 결함은 **partition이 prole로 전환될 때 recovery retry 요청을 drain하지 않아** stack overflow나 primary index silent corruption을 일으켰다. 6.1.0.47부터 8.1.1.x까지 여러 라인이 영향을 받았고 8.1.2.0에서 수정되었다 **[문서]** ([8.1.2](https://aerospike.com/docs/database/release/8-1-2)). 역할 전환 시점의 in-flight와 retry 정리가 가장 깨지기 쉬운 지점이라는 뜻이다. 노드 재기동 시 일부 레코드의 구버전이 ship될 수 있다는 KB도 있다(본문 미확인) **[미확인]** ([KB](https://support.aerospike.com/hc/en-us/articles/49939270527643-XDR-can-ship-older-version-of-some-records-when-a-node-restarts)).

### A9. SC 모드와 버전 정책: CE 재구현에는 해당하지 않는다

SC namespace에서는 replication이 끝나지 않은 레코드를 ship하지 않도록 `sc-replication-wait-ms`(5~1000, 기본 100)만큼 dequeue를 미룬다. ship 시점에 미복제로 판정되면 re-replication 트랜잭션을 넣고, 그것이 성공한 뒤에만 ship한다. SC 목적지에 NSUP 삭제를 보내려면 `strong-consistency-allow-expunge`가 필요하고, 없으면 abandon result 22가 난다. 클러스터 간 strong consistency는 불가능하다 **[문서]** ([Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/), [5.0 blog](https://aerospike.com/blog/enabling-global-data-architecture-whats-new-in-xdr-5-0)). 7.2의 `ship-versions-policy all|interval`은 이전 버전이 ship될 때까지 소스 쓰기를 대기시키거나 `AS_ERR_XDR_KEY_BUSY`(32)로 거부해 버전 순서를 강제한다. 한 DC라도 이 정책이면 쓰기가 전역적으로 막힌다. CE의 `as_xdr_ship_check()` 훅(OK/NEAR/FAR)이 이 기능의 진입점이다 **[문서 + CE 소스]**. CE에는 SC가 없고, 우리는 최종 상태 수렴을 목표로 하므로 둘 다 범위 밖이다. 8.0의 MRT(트랜잭션)도 "같은 레코드를 양쪽에서 쓰지 않는 것이 확실하지 않으면 active-active XDR과 섞지 말라"는 공식 경고가 있다 **[문서]** ([Transactions](https://aerospike.com/docs/database/learn/transactions)).

### A10. 모니터링: 19개 DC 지표와 목적지 namespace 카운터

| 범주 | 지표 (`get-stats:context=xdr;dc=..;namespace=..`, Prometheus `aerospike_xdr_*`) |
|---|---|
| 진행 게이지 | `lag`(now − 가장 뒤처진 partition LST, recovery 중에는 계단형), `in_queue`, `in_progress`, `recoveries_pending`, `throughput` |
| 완료 카운터 | `success`, `abandoned`, `not_found`, `filtered_out`, `bytes_shipped`(6.1) |
| 재시도 카운터 | `retry_conn_reset`, `retry_dest`, `retry_no_node`(5.1) |
| 기타 | `recoveries`, `hot_keys`, `compression_ratio`, `uncompressed_pct`; DC 전용 `latency_ms`, `lap_us`, `nodes`(5.3) |
| namespace(목적지) | `xdr_client_write_*`, `xdr_client_delete_*`, `xdr_from_proxy_*`, `fail_xdr_forbidden`, `fail_xdr_lost_conflict`, `fail_client_lost_conflict`(5.6) |
| namespace(소스) | `xdr_tombstones`, `xdr_bin_cemeteries`(5.5), `fail_xdr_key_busy`, `nsup_xdr_key_busy`(7.2) |

출처: [Metrics](https://aerospike.com/docs/database/reference/metrics), [Lifecycle](https://aerospike.com/docs/database/manage/xdr/lifecycle/). 6.0+ ticker는 `{ns} xdr-dc <DC>: lag .. throughput .. bytes-shipped .. in-queue .. in-progress .. complete (s,a,nf,fo) retries (nn,cr,d) recoveries (r,p) hot-keys ..`와 `xdr-dc <DC>: nodes .. latency-ms ..` 두 줄이다 ([Logs](https://aerospike.com/docs/database/reference/logs)). 공식 알람 규칙은 다음과 같다. `lag>5`(2m), `rate(abandoned)>0`, `rate(retry_no_node)>0`, `rate(retry_conn_reset)>2/s`, `rate(retry_dest)>5/s`, `latency_ms>100`, `lap_us>75000`(period-ms의 75%), 그리고 **`increase(recoveries)>0`은 critical**이다 ([aerospike_rules.yml](https://github.com/aerospike/aerospike-monitoring/blob/master/config/prometheus/aerospike_rules.yml)). CE에서도 목적지 측 `xdr_client_*`, `xdr_from_proxy_*`, `fail_xdr_forbidden`은 이미 집계된다(`write.c`, `delete.c`) **[CE 소스]**. 재구현이 같은 이름과 라벨을 쓰면 공식 Grafana 대시보드 16123과 알람 규칙을 그대로 재사용할 수 있다.

### A11. 제약사항: 공식 문서가 인정한 한계

공식 문서가 인정한 한계는 다음과 같다. truncate는 ship되지 않는다. 만료와 eviction은 기본적으로 ship되지 않는다. convergence는 **중간 업데이트를 잃는다**. 공식 권고는 디지털 지갑처럼 중간 상태가 중요하면 multi-site clustering을 쓰라는 것이다 ([Architecture](https://aerospike.com/docs/database/learn/architecture/xdr/)). **같은 bin에 대한 동시 increment나 CDT 수정은 bin 전체 LWW로 한쪽이 사라진다.** 정확한 카운터의 모범 사례는 "DC별 카운터 bin 분리"이고 ([Forum](https://discuss.aerospike.com/t/bin-convergence-and-support-of-multiple-counters-in-xdr/9267)), map key 단위 수렴은 지원하지 않는다. replace는 금지되고, NTP에 의존하며, clock skew가 있으면 로컬 쓰기가 error 28로 실패한다. MRT와 active-active는 섞지 말라고 한다. ring 형태의 chain은 금지된다. 8.1.1+ 소스는 목적지가 5.0.0.3 이상이어야 한다. 8.2부터는 64단계를 넘는 CDT 중첩이 수신 측에서 거부된다 **[문서]** ([Convergence](https://aerospike.com/docs/database/manage/xdr/convergence), [8.1.1](https://aerospike.com/docs/database/release/8-1-1), [8.2.0](https://aerospike.com/docs/database/release/8-2-0)). 또한 bin convergence는 bin마다 독립적으로 수렴하므로 **bin 간 불변식(함께 바뀌어야 하는 두 bin)이 깨질 수 있다** **[추론]**.

### A12. 버전별 변경 이력: 5.0 재설계 이후는 기능 추가와 성능 개선이 대부분이다

| 버전 | XDR 관련 핵심 변경 |
|---|---|
| 5.0 | digest log 제거, 큐+LST+recovery 재설계, 계층형 설정, xdr tombstone, rewind, `ship-only-specified-bins` (AER-6200) |
| 5.1 | `write-policy`, `period-ms`, `sc-replication-wait-ms`, `compression-level`, `retry_no_node`. LST가 없으면 now부터 전송하도록 했다가(AER-6240) 누락 위험으로 되돌림(AER-6365) |
| 5.2 | `bin-policy`, `remote-namespace`, `xdr-bin-tombstone-ttl`, `downgrading`(5.2.0.17) |
| 5.3 | expression filter(`xdr-set/get-filter`), `nodes`, SMD 저장 throttling, bin tombstone TTL 24h, 같은 레코드의 모든 버전을 같은 service thread로 전송(AER-6331) |
| 5.4 | **bin convergence**(AER-6299: `conflict-resolve-writes`, `src-id`, `ship-bin-luts`) |
| 5.5 | convergence 상태에서 레코드 삭제 지원(bin cemetery, `xdr_bin_cemeteries`), `max-recoveries-interleaved` |
| 5.6 | `fail_xdr_lost_conflict`, `fail_client_lost_conflict`, connector에 항상 LUT 전송 |
| 5.7 | 정적 DC 없이 동적 구성 가능(AER-6443) |
| 6.0 | ticker를 ns별로 분리, `compression-threshold`, `no-bins`, retry 시 필터 재적용 |
| 6.1 / 6.4 | `bytes_shipped`, partition affinity(AER-6565/6633), `max-used-service-threads` 제거 |
| 7.2 | `ship-versions-policy/interval`, error 32, `ns=`→`namespace=` |
| 8.0 | MRT. active-active와 혼용 비권장, `disable-mrt-writes` |
| 8.1.0 | N:1 `remote-namespace`, 중복 add/remove 오류, convergence 다수 bin 성능 개선 |
| 8.1.1 | `recovery-threads`(병렬 recovery), build 버전으로 목적지 기능 판단 |
| 8.1.2 | **AER-6898**: prole 전환 시 recovery retry drain 수정 |
| 8.2.0 | CDT 중첩 64 제한, `AS_ERR_FORBIDDEN` subcode(XDR filter block, REPLACE 금지, clock skew stop-writes) |

출처: [Archive](https://aerospike.com/docs/archived/aerospike-release-notes.html), [6.1](https://aerospike.com/docs/database/release/6-1), [6.4](https://aerospike.com/docs/database/release/6-4), [7.2](https://aerospike.com/docs/database/release/7-2), [8.0](https://aerospike.com/docs/database/release/8-0), [8.1.0](https://aerospike.com/docs/database/release/8-1-0), [8.1.1](https://aerospike.com/docs/database/release/8-1-1), [8.1.2](https://aerospike.com/docs/database/release/8-1-2), [8.2.0](https://aerospike.com/docs/database/release/8-2-0), [Error subcodes](https://aerospike.com/docs/database/reference/error-subcodes). AER-6795와 AER-6804의 내용, 그리고 7.0/8.0 패치 레벨의 XDR 수정 목록은 **[미확인]**이다.

### A13. 와이어 프로토콜: XDR 쓰기는 비트 몇 개를 더한 일반 쓰기다

XDR 쓰기는 별도 프로토콜이 아니다. 구성은 다음과 같다 **[CE 소스]** ([proto.h](https://github.com/aerospike/aerospike-server/blob/master/as/include/base/proto.h)).

| 계층 | 형식 |
|---|---|
| proto 헤더 8B | `version=2`, `type`(1 INFO, 2 SECURITY, 3 AS_MSG, 4 AS_MSG_COMPRESSED, **5 INTERNAL_XDR**), `sz:48` BE, 최대 128MiB |
| as_msg 22B | `header_sz, info1..info4, result_code, generation u32, record_ttl u32, transaction_ttl u32, n_fields u16, n_ops u16` |
| XDR 비트 | `info1 & 0x10 (AS_MSG_INFO1_XDR)`. 삭제는 `info2 = WRITE|DELETE`, durable은 `0x10`(CE에서는 25로 거부). replace는 `info3 CREATE_OR_REPLACE(0x10)/REPLACE_ONLY(0x20)` |
| field | `u32 size(+type) / u8 type / data`. **14 = LUT "for XDR writes only"**(8B BE). 8은 미사용. 모르는 type은 debug 로그만 남기고 건너뜀(`transaction.c`) |
| op | `u32 op_sz / u8 op / u8 particle / u8 {has_lut:1, unused:7} / u8 name_sz / name / [8B LUT if has_lut] / value`. NULL particle WRITE = bin 삭제, DELETE_ALL=14 |
| 압축 | type 4 = `proto + u64 orig_sz + zlib(원본 전체)`. **CE `as_proto_uncompress()`는 25를 반환**(`proto_ce.c`) |
| 결과 코드 | 22 FORBIDDEN, 25 ENTERPRISE_ONLY, 27 FILTERED_OUT, 28 LOST_CONFLICT, 32 XDR_KEY_BUSY. 10은 "XDR permanent error로 재활용" 주석 |

CE 수신 경로에서 XDR 비트가 바꾸는 것은 다섯 가지다. 소켓 버퍼 튜닝(15/5MiB, Nagle on), `reject-*` 필터, `xdr_client_*` 통계, "레코드가 없는데 bin 삭제만 하는" 쓰기의 NOT_FOUND 면제, batch 하위 트랜잭션에서의 **XDR 비트와 `has_lut` 제거**(`batch.c`)다. 목적지 레코드의 LUT와 generation은 메시지 값이 아니라 **목적지의 now와 로컬 증가값**으로 정해진다(`rw_utils.c`의 `advance_record_version`) **[CE 소스]**. **src-id를 담는 와이어 필드는 공개 소스 어디에도 없다.** EE가 src-id를 어떻게 전달하는지는 **[미확인]**이다. 후보는 64비트 op LUT의 상위 비트, `unused_flags`, CE가 모르는 field 세 가지다 **[추론]**. 공개 Java 클라이언트는 `WritePolicy.xdr`로 info1 비트만 켤 수 있고 op flags는 항상 0으로 쓴다. 즉 `has_lut`를 보내는 공개 클라이언트는 없다 ([Command.java](https://github.com/aerospike/aerospike-client-java/blob/master/client/src/com/aerospike/client/command/Command.java), [WritePolicy.java](https://github.com/aerospike/aerospike-client-java/blob/master/client/src/com/aerospike/client/policy/WritePolicy.java)). 우리 쪽에는 EE 와이어 호환 요구가 없으므로 이 공백은 문제가 되지 않는다. 형식은 우리가 정한다.

### A14. generation 질문, 다시 보기: EE도 DC 간 generation을 맞추지 않는다

EE에서 generation은 **DC마다 독립**이다. XDR write와 로컬 write가 모두 일어나면 generation이 2 증가한다는 설명에 Aerospike 측이 "absolutely correct"라고 확인했다 **[문서/포럼]** ([Forum](https://discuss.aerospike.com/t/how-generation-field-gets-updated-when-xdr-is-replicating-the-record/6837)). CE 소스도 같다. `generation_check()`는 로컬 `r->generation`과만 비교하고, `advance_record_version()`은 XDR write에서도 generation을 증가시킨다 **[CE 소스]**. XDR 메시지에 소스 generation을 싣는 경로는 확인되지 않았다 **[미확인]**. 결론은 이전 답변과 같다. **generation은 로컬 CAS용 단조 카운터로 남기고, 전역 버전은 (HLC LUT, src-id)로 표현한다.** generation을 맞추려 하면 두 문제가 생긴다. 목적지가 소스 값을 덮어쓰면 로컬 CAS가 ABA에 노출된다. 동시 쓰기에서 두 DC가 같은 generation을 각각 다른 내용으로 만드는 일도 막을 수 없다. 전역 낙관적 동시성이 필요하다면 서버 표현식의 레코드 last-update 메타데이터를 쓰기 조건으로 거는 방식을 검토할 수 있다. 다만 이것도 **로컬 원자성일 뿐 DC 간 lost update를 막지는 못한다** **[추론/설계 제안]**.

---

## Part B. 갭 분석: EE 기능 → CE 현황 → 우리 설계

### B1. 기능별 매핑표

우선순위: **M**(must, v1 필수), **S**(should, v1 권장), **L**(later), **X**(out-of-scope). "서버"는 asd 패치, "데몬"은 `asxdrd`를 뜻한다.

| # | EE 기능 | CE 8.1.2.5 현황 (파일) | 우리 설계 | 위치 | 우선 |
|---|---|---|---|---|---|
| 1 | 변경 캡처: DC×ns×pid 큐(digest+LUT) | `as_xdr_submit`/`get_submit_info` no-op (`as/src/base/xdr_ce.c`). 호출부는 `write.c:926`, `udf.c:972`, `read_touch.c:493`, `record.c:242,349`에 존재 | **ns×pid 단일 ring**(DC 구분 없음. DC별 커서는 데몬이 가짐). 엔트리 {seq, digest, lut, flags}, `lost_upto_lut` 워터마크 | 서버 | M |
| 2 | prole 큐 유지와 인계 판정 | replica write submit 호출 존재(`record.c`) | prole ring도 유지. 인계 시 `lost_upto_lut ≤ LST`이면 ring 신뢰, 아니면 recovery | 서버+데몬 | M |
| 3 | 삭제 캡처 | `drop_master`에 submit 없음(`delete.c:519`), `convert_to_write` 스텁(`rw_utils_ce.c:48`) | XDR ns의 모든 삭제를 `convert_to_write`로 **delete-all write**(cemetery)로 변환. 기존 write 훅이 자동으로 submit함 | 서버 | M |
| 4 | LST per (DC, ns, pid), SMD 영속 | 없음. `as_xdr_init` 스텁 | 데몬이 계산하고 **예약 set `_asxdr`**에 체크포인트. global min은 SMD에 보조 저장 | 데몬(+서버 info) | M |
| 5 | Recovery(index 스캔 LUT>LST), interleaved/parallel | 없음 | **메타데이터 포함 partition scan**(tombstone, bin LUT/src 포함) + `last_update > LST` 필터. 데몬 스케줄러는 두 모드 지원 | 서버(scan)+데몬 | M |
| 6 | ship 시점 로컬 읽기 | `PROTO_TYPE_INTERNAL_XDR`→`as_xdr_read` 빈 함수(`thr_tsvc.c:121`) | 데몬이 loopback으로 **메타데이터 포함 read**(op `has_lut`로 bin 버전 반환, tombstone 포함) | 서버(응답 인코딩)+데몬 | M |
| 7 | DC thread, window(50), retry 3분류, `max-throughput`, `delay-ms`, hot-key | 없음 | 데몬 shipper: partition별 window, retry queue+backoff, rate limiter, digest 기반 dedupe | 데몬 | M(S: delay/hot-key) |
| 8 | 원격 tender와 master 직송 | 없음 | **데몬↔데몬 스트림**. 수신 데몬이 로컬 클러스터를 tend(`peers-clear-std`, `replicas`)하고 master에 적용 | 데몬 | M |
| 9 | TLS/auth(`auth-mode`, pki) | `security_ce.c`는 51 응답. TLS는 EE 기능 **[확인 필요]** | WAN 구간은 데몬 간 **mTLS 1.3**. 로컬 asd 구간은 loopback | 데몬 | M |
| 10 | 압축(zlib, threshold) | `proto_ce.c` 25 반환 | 데몬 간 프레임을 zstd로 배치 압축 | 데몬 | S |
| 11 | bin convergence 저장(bin lut 40b, src 8b, xdr_write) | `as_bin` 필드 존재. LUT flat 직렬화 동작(`flat.c`). src/xdr_write 직렬화 스텁(`flat_ce.c:167~195`). `prepare_bin_metadata`가 LUT 제거(`rw_utils_ce.c:137`) | 스텁 구현, ns 옵션 `xdr-merge true`(EE `conflict-resolve-writes`에 해당)일 때 항상 bin 메타 유지 | 서버 | M |
| 12 | bin LWW 판정(`resolve_bin` 등) | 전부 "항상 승리" 스텁(`rw_utils_ce.c:192~230`) | §C2 규칙 구현(엄격 >, 동률은 수신 측 패배), floor 적용 | 서버 | M |
| 13 | 로컬 쓰기 역행 거부(28) | 없음 | **거부하지 않음**. HLC `t=max(now, rec.lut+1)`. skew 가드와 메트릭 | 서버 | M (EE와 의도적으로 다름) |
| 14 | 레코드 LUT 규칙 | `as_record_set_lut`가 `now > lut`일 때만 전진(`record_ce.c:64`) | `max(now, lut+1)`(HLC). XDR 적용 시 `max(now, lut+1, max incoming lut)` | 서버 | M |
| 15 | replace 금지 | `forbid_replace` false | replace를 **"기존 bin 중 새 집합에 없는 것 → tombstone"**으로 변환해 허용 | 서버(`write.c`) | S (의도적으로 다름) |
| 16 | bin tombstone + `xdr-bin-tombstone-ttl` | `as_bin_is_tombstone` false(`bin_ce.c:64`), 설정 거부 | bin tombstone 구현. GC는 **전역 safe-LUT** 기준(시간 TTL은 보조) | 서버+데몬 | M |
| 17 | durable delete / bin cemetery | 25 거부(`validate_delete_durability`) | XDR ns에서는 **모든 삭제를 cemetery로**. record 수준 **delete floor** 추가 | 서버 | M (확장) |
| 18 | XDR tombstone(expunge용) + xdr tomb raider | 없음 | 별도 개념 없음(#17에 포함). 삭제 tombstone은 충돌 메타데이터로 유지 | — | M (흡수) |
| 19 | tomb raider(eligible-age + XDR shipped + 디스크 cenotaph) | 스텁(`drv_ssd_ce.c:169`, `drv_mem_ce.c:64`) | memory 엔진 먼저, SSD는 cenotaph mark/unmark 스캔 구현. 조건은 `lut < global_safe_lut ∧ age > grace` | 서버 | M(mem) / M(SSD, 2차) |
| 20 | `ship-nsup-deletes`(만료/eviction) | `nsup.c` → `drop_local`(`delete_ce.c:71`) | 만료는 **ship하지 않음**(void_time 수렴으로 양측이 독립 만료). XDR ns에서 eviction 금지 권고 | 운영 정책 | S |
| 21 | truncate(미전송) | `truncate.c`에 LUT 기반 `as_truncate_cmd` 존재 | v1 미전송(EE와 동일). 이후 데몬이 LUT 지정 truncate를 원격에 전달 | 데몬 | L |
| 22 | `forward` / xdr_write 루프 방지 | `set_xdr_write` 스텁(`rw_utils_ce.c:171`) | **origin 필터**: `bin.src_id == local`만 ship. `submit_info.xdr_write`로 XDR 적용 이벤트를 ring에서 표시해 건너뜀 | 서버+데몬 | M |
| 23 | `reject-xdr-writes`/`reject-non-xdr-writes` | 동작함(`rw_utils.c xdr_allows_write`) | 그대로 재사용(전환과 유지보수에 활용) | — | 완료 |
| 24 | bin/set 필터(`ship-set`, `ignore-set`, `ship-bin`, `ignore-bin`) | 없음 | 데몬 측 set 필터. bin 필터는 수렴을 깨므로 제한적으로 제공 | 데몬 | S(set)/L(bin) |
| 25 | expression 필터 | `xdr-set-filter` ee_only | 데몬이 ship read에 filter expression을 실음(서버가 27 반환). tombstone 주의 | 데몬 | L |
| 26 | `ship-versions-policy`, `as_xdr_ship_check` | OK 고정 스텁 | 범위 밖(최종 상태 수렴이 목표) | — | X |
| 27 | SC 연동 | CE에 SC 없음 | 범위 밖 | — | X |
| 28 | rewind, 동적 DC/ns add/remove | 없음 | 데몬 admin API(`rewind=N|all`), LST 재설정 + recovery | 데몬 | M(rewind)/S |
| 29 | 지표 19종, ticker, `xdr-dc-state` | 없음 | 데몬이 **EE와 같은 이름**으로 Prometheus 노출. partition 상태 덤프. 서버에 `fail_*_lost_conflict`, `xdr_bin_cemeteries` 추가 | 데몬+서버 | S |
| 30 | batch로 XDR 적용 | `batch.c`가 XDR 비트와 has_lut 제거 | v1은 단건 파이프라이닝. 이후 batch 보존 패치 | 서버 | L |
| 31 | `remote-namespace` 매핑, connector, XDR Proxy | 없음 | 매핑은 L, connector/Proxy는 X | 데몬 | L/X |
| 32 | generation | 로컬 증가 | EE와 동일(로컬 전용) | — | 완료 |
| 33 | TTL(남은 TTL ship) | — | 절대 void_time ship, **max-merge** | 서버+데몬 | M |
| 34 | MRT | `mrt_*_ce.c` 스텁 | 범위 밖. XDR ns에서 MRT 사용 금지 | — | X |

### B2. EE와 의도적으로 다르게 가는 지점과 그 이유

| 차이 | EE | 우리 | 이유와 대가 |
|---|---|---|---|
| shipping 위치 | asd 안(DC thread + service thread) | **별도 데몬** | 사용자 요구사항이다. CE에 TLS, 압축, 인증이 없으므로 데몬이 WAN 계층을 맡는 것이 자연스럽다. 서버 패치 면적이 줄어 upstream rebase가 쉽고, WAN 장애가 asd 프로세스에 전파되지 않는다. 대가로 loopback read 홉이 추가되고(EE는 프로세스 안에서 post-write-cache를 읽음), 노드별로 데몬을 감독해야 하며, 인계 정합성을 위한 서버 ring/API가 필요하다 |
| src-id 전달 | 비공개 | **op LUT 8바이트의 상위 8비트에 src-id**를 넣고 op flags 바이트의 bit1(`unused_flags`의 첫 비트)로 표시. 하위 40비트는 LUT | 파서 변경이 최소이고 `as_msg_op_meta_sz`는 그대로다. EE 호환은 요구사항이 아니다 |
| LUT 생성 | wall clock. 로컬 쓰기가 미래 bin을 만나면 28 거부 | **HLC**: `max(now, rec.lut+1)`. 거부하지 않음 | 관측한 값 위에 쓰는 로컬 쓰기는 인과적으로 나중이므로 이기는 것이 맞다. 애플리케이션이 28 재시도 로직을 가질 필요가 없다. 대가로 미래 LUT가 전파될 수 있어(시계가 튄 노드) skew 가드(경고 임계와 하드 상한)가 필수다 |
| 비 durable 삭제 | XDR tombstone(ship 후 즉시 제거) | **cemetery로 유지**(bin tombstone + delete floor) | 사용자 요구는 "삭제를 최대한 신뢰성 있게"이다. EE에서는 expunge가 수렴 보장 밖이다. 대가로 삭제마다 index 엔트리와 디스크 블록이 GC 때까지 남는다 |
| delete floor | 없음(cemetery에 없던 bin의 판정은 [미확인]) | 레코드 수준 `(F.lut, F.src)`. 버전이 F 이하인 bin 쓰기는 무시 | 삭제와 동시에 다른 DC에서 **새 bin**을 만든 늦은 쓰기가 부활하지 않게 막는다. 상태가 LWW-map + floor라는 반격자(semilattice)가 되어 수렴을 증명할 수 있다 |
| replace | 금지(REPLACE forbidden) | 기존 bin을 tombstone으로 바꾸는 변환 | 애플리케이션 변경이 필요 없다. 대가로 replace가 기존 bin을 읽어야 해서(`ignore_record_on_device` 해제) 비용이 늘어난다 |
| tombstone GC | `tomb-raider-eligible-age` + "ship 완료"(나가는 쪽). 들어오는 쪽은 시간으로 보호 | **양방향 워터마크**: 모든 (src DC→dst DC, pid) LST의 최솟값 > tombstone LUT, 그리고 age > grace | 늦게 도착한 옛 쓰기에 의한 부활을 원리적으로 차단한다. 대가로 한 DC가 장기간 끊기면 tombstone이 쌓인다(상한 정책 필요) |
| 루프 방지 | `forward=false` + xdr_write 표식 | **origin(src-id) 필터** + xdr_write 이벤트 생략 | bin마다 출처가 있으므로 더 정확하다. 3개 이상 DC는 EE와 마찬가지로 full mesh가 필요하다 |
| void_time | 남은 TTL을 그대로 적용(마지막 도착 기준) | **max-merge**(0=무기한은 +∞로 취급) | 교환법칙이 성립해 수렴하므로 만료를 ship할 필요가 없다. 대가로 TTL을 줄이는 변경은 전파되지 않는다 |

---

## Part C. 개발 계획

### C1. 목표 아키텍처와 핵심 불변식

```
 DC1 (CE 8.1.2.5 patched, src-id=1)                       DC2 (src-id=2)
 node A ┌──────────────────────────────┐                   node X ┌──────────────────────────────┐
        │ asd                          │                          │ asd                          │
        │  · per-(ns,pid) change ring  │◄─ pull(loopback) ─┐      │  · ring / merge / tombstones │
        │  · bin LWW merge, HLC, floor │                   │      │                              │
        │  · meta read/scan, tomb raid │◄─ meta read ──────┤      │◄── XDR apply (to masters) ─┐ │
        └──────────────────────────────┘                   │      └────────────────────────────┼─┘
        asxdrd-A: ownership · shipper · LST · recovery ════╪═ mTLS stream (batch+ack) ════► asxdrd-X: receiver/applier
                  · receiver/applier · GC watermark  ◄═════╪═ (reverse direction, same) ═════  shipper ...
```

모든 노드에 `asxdrd`가 하나씩 붙는다. 각 데몬은 **자기 노드가 master인 partition만** ship하고, 받은 배치는 자기 DC의 해당 master로 적용한다(tended client). 반드시 지켜야 할 불변식은 다섯 가지다. **I1(병합 반격자):** 레코드 상태 = (floor F, bin마다 (ver, value|tomb)). 적용은 원소별 max이므로 교환·결합·멱등이 성립하고, 모든 버전이 모든 DC에 도달하면 수렴한다. **I2(LST):** partition의 LST(dc) 이하 LUT를 가진 로컬 origin 버전은 모두 dc에 **커밋 ack**되었다. **I3(ship 내용):** ship 시점에 읽은 레코드에서 `src==local ∧ ver.lut > LST_at_read`인 모든 bin과 tombstone, 그리고 floor(로컬 origin일 때)를 보낸다. 로컬 bin 쓰기의 LUT는 그 순간의 레코드 LUT와 같으므로 이벤트 LUT 기준 LST와 정합한다. **I4(ring 신뢰):** `lost_upto_lut(pid) ≤ LST(dc,pid)`일 때만 ring으로 이어 가고, 아니면 recovery한다. **I5(GC):** tombstone과 floor는 `ver.lut < min over all (src,dst,pid) LST`이고 grace가 지난 뒤에만 제거한다.

### C2. 병합 규칙 명세 (서버 구현 기준)

버전 `v=(lut:40, src:8)`은 사전식으로 비교한다. 레코드 메타는 `rec.lut`(HLC, `≥` 모든 bin lut와 F.lut), `F`(없으면 (0,0)), `void_time`, `generation`(로컬)이다.

| 연산 | 규칙 |
|---|---|
| 로컬 쓰기(비 XDR) | `t = max(now_ms, rec.lut+1)`. 쓴 bin은 `(t, S_local)`, NULL 쓰기와 bin 삭제는 tombstone `(t,S)`, delete-all과 replace에서 빠진 bin은 tombstone `(t,S)`. 거부는 없다. `rec.lut − now > warn_skew`이면 `hlc_ahead` 메트릭을 올리고, `> hard_skew`(기본 60s 제안)이면 22 subcode로 거부할지는 결정 사항이다 |
| 로컬 삭제 | `convert_to_write` → 모든 bin을 tombstone `(t,S)`로, `F=(t,S)`, 레코드를 non-live(cemetery)로. generation 체크와 필터는 기존 drop 경로의 의미를 유지 |
| cemetery 위 로컬 생성 | `t > F`이므로 정상 적용되어 live로 복귀. 지워진 bin은 계속 tombstone |
| XDR 적용(bin op `v_i`) | `cur = bin 존재 ? ver(bin) : F`. **`v_i > cur`일 때만 적용**. 동률은 무시하여 멱등. tombstone op도 같은 규칙 |
| XDR 적용(floor `F_in`) | `F_in > F`이면 `F=F_in`으로 두고, `ver ≤ F`인 bin과 tombstone은 제거한다(floor가 지배). live bin이 없으면 cemetery |
| 결과 코드 | 하나 이상 이기면 OK, 전부 지면 28. 데몬은 둘 다 종결 성공으로 취급. `fail_xdr_lost_conflict` 증가 |
| rec.lut / generation | 변경이 있을 때만 `rec.lut = max(now, rec.lut+1, max v_i.lut)`, generation++. XDR 적용 이벤트는 ring에 `xdr_write` 플래그로 기록 |
| void_time | `max(local, incoming)`(0 = 무기한 = +∞) |
| UDF | `udf_resolve_bin`과 `udf_delete_bin`도 로컬 쓰기 규칙(HLC) 적용 |

이 규칙은 LWW-element-map에 delete floor를 붙인 state-based CRDT다. **lost update는 "같은 bin에 대한 진짜 동시 쓰기"에서만 생기고**, 그때도 결정적으로 같은 승자가 남는다. 카운터와 CDT의 동시 수정은 EE와 똑같이 한쪽을 잃는다. 이를 해결하는 DC별 bin 가이드나 CRDT 카운터 타입은 L 범위다.

### C3. 서버 패치 목록 (CE 8.1.2.5 기준)

| 영역 | 파일·함수 | 변경 | 단계 |
|---|---|---|---|
| 설정 | `as/src/base/cfg.c`(`CASE_XDR_BEGIN`, ns 옵션), `as/include/base/cfg.h` | `xdr { src-id }`만 허용하고 나머지 dc 컨텍스트는 거부 유지. ns 옵션 `xdr-merge`(신규 또는 `conflict-resolve-writes` 재사용), `xdr-tombstone-grace`, `xdr-hlc-warn/hard-skew-ms`. 선택: `AS_NAMESPACE_SZ 2` 상향 | P1 |
| bin 메타 영속 | `as/src/storage/flat_ce.c:167~195`, `set_flat_xdr_state`, `set_remote_record_xdr_flags` | src-id와 xdr_write pack/unpack 구현(flat 공용부의 LUT 처리 재사용). replica와 migration pickle에 자동으로 실림 | P1 |
| 메타 준비 | `rw_utils_ce.c:137 prepare_bin_metadata`, `:176 touch_bin_metadata` | merge ns에서 `rd->bin_luts=true` 유지, 신규 bin 버전 스탬프 | P1 |
| 병합 | `rw_utils_ce.c:192~230 forbid_resolve/resolve_bin/udf_resolve_bin/delete_bin/udf_delete_bin/write_resolved_bin/delete_all_bins` | §C2 구현, packed src 해석, floor 비교, `n_won` | P1 |
| bin tombstone | `as/src/base/bin_ce.c:64 as_bin_is_tombstone`, `as_bin_is_live`, `:82 as_bin_empty_if_all_tombstones` | tombstone 표현(particle 없음 + 메타), 비교 | P1 |
| HLC | `as/src/base/record_ce.c:64 as_record_set_lut` | `max(now, lut+1)`. skew 메트릭 | P1 |
| replace 변환 | `as/src/transaction/write.c`(`write_master_policies`, `ignore_record_on_device`) | merge ns에서 replace 시 기존 bin을 읽어 tombstone으로 변환 | P1 |
| 와이어 수신 | `as/include/base/proto.h`, `as/src/base/proto.c`, `transaction.c` | op flags bit1 = packed src. 신규 field(예: 50 `XDR_META`: floor, void_time abs, flags). 미사용 번호 중 상류 충돌이 적은 값을 선택(클라이언트가 45를 사용하므로 피함) | P1 |
| 메타 read 응답 | `proto.c`(response builder), `read.c` | 요청 플래그(예: field `XDR_META` 존재 + XDR 비트)가 있으면 bin마다 `has_lut`+packed src, tombstone을 NULL op로, field 14에 rec.lut, `XDR_META`에 floor/void_time 포함. cemetery도 반환 | P1 |
| record tombstone | `record_ce.c:89 as_record_is_live`, `:83 is_binless`, `:104 drop_stats`, `:112 transition_stats`, `rw_utils_ce.c:186 transition_delete_metadata`, `:240 write_delete_record`, `rw_utils_ce.c:65 validate_delete_durability`, `:48 convert_to_write`, `:54 convert_batched_to_write` | XDR ns의 모든 삭제를 cemetery로. `index.h`의 `tombstone`/`xdr_bin_cemetery` 비트 사용. 통계 `xdr_bin_cemeteries` | P2 |
| 공용 경로 검증 | `read.c`, `query.c`, `udf.c`, `nsup.c`, `set_index.c`, `sindex/populate.c`, `drv_ssd.c`(cold start), `fabric/partition*.c` | 이미 tombstone을 인지하므로 동작을 **검증**한다. 결함이 있으면 최소 수정 | P2 |
| tomb raider | `as/src/storage/drv_mem_ce.c:64`, `drv_ssd_ce.c:169`, `storage.c:211` | memory: index 순회 후 제거. SSD: cenotaph mark → 디스크 스캔 unmark → 제거(EE 문서 방식). 조건은 I5 | P2(mem) / P4(SSD) |
| safe-LUT 수신 | `thr_info.c`, `smd.c` 신규 모듈 `asxdr` | info `asxdr-safe-lut:namespace=..;lut=..`(단조 증가만 허용) → SMD로 클러스터 전파. `asxdr-lst-floor` 보조 저장 | P2 |
| 변경 ring | `as/src/base/xdr_ce.c` 대체(`xdr_ee`가 아닌 자체 `xdr_ext.c`), `xdr.h` API 유지 | ns×pid 링버퍼(엔트리 32B: seq u64, digest 20B 일부/전체, lut 40b, flags), 크기 설정, overflow 시 `lost_upto_lut=max(dropped lut)`, 재기동 시 `lost_upto_lut=∞`. `as_xdr_init/start` 순서 유지 | P3 |
| ring pull API | `thr_tsvc.c:121`의 `PROTO_TYPE_INTERNAL_XDR` → `as_xdr_read` | loopback 피어만 허용. 요청 {ns, pid 집합, cursor, max, wait_ms} → 응답 {entries, per-pid head_seq, lost_upto_lut, role}. long-poll. 대안은 info 명령 | P3 |
| 메타 scan | `as/src/query/query.c`(basic/partition scan), `proto.c` | 메타 응답 형식으로 tombstone과 cemetery 포함. `last_update() > LST` 필터 결합 | P3 |
| 지표 | `namespace.c`, `thr_info.c` | `fail_xdr_lost_conflict`, `fail_client_lost_conflict`(HLC에서는 0), `xdr_bin_cemeteries`, `asxdr_ring_*`, `hlc_ahead` | P1~P3 |
| (선택) batch | `as/src/base/batch.c` | loopback/XDR 세션에서 XDR 비트와 has_lut 보존 | P5 |

패치는 대부분 CE 전용 `*_ce.c`에 몰려 있다. 공용 파일 수정은 `write.c`(replace), `proto.c/proto.h`(와이어), `query.c`(scan), `cfg.c`, `thr_info.c`로 한정된다. 그래서 상류의 CE 릴리스를 rebase할 때 충돌이 적다. 패치는 기능 단위 시리즈(quilt 또는 git 브랜치)로 관리한다.

### C4. 데몬 `asxdrd` 구성요소

| 컴포넌트 | 책임 | 핵심 설계 |
|---|---|---|
| ownership tracker | 로컬 노드의 master/prole partition 파악 | `replicas`와 `partition-generation` 폴링(1s). 변화가 생기면 상태 머신에 인계·반납 이벤트 전달 |
| partition FSM | (dc, ns, pid)마다 `NOT_OWNED / NORMAL / RECOVERY_PENDING / RECOVERING` | 인계 시 I4 판정. **반납 시 in-flight와 retry를 반드시 drain 또는 폐기한 뒤 LST를 기록**(AER-6898 교훈) |
| feed reader | ring long-poll, DC별 커서 | gap(`lost_upto_lut` 상승)을 감지하면 해당 pid는 recovery |
| pending/dedupe | digest 기준 합치기, `delay-ms`, hot-key 억제 | partition별 최소 미완료 LUT 추적 → LST 계산 |
| reader | loopback 메타 read. recovery는 메타 scan | I3 필터(origin, `lut > LST`). `not_found`/`filtered_out` 분류 |
| shipper | DC별 partition window(기본 50, EE 값 준용), 배치 구성, rate limit | 배치 프레임에 seq를 부여하고 누적 ack. retry 분류: conn reset / dest 일시 오류 / 영구 오류(abandoned 로그와 DLQ 파일) |
| WAN transport | mTLS 1.3, zstd, 다중 스트림, credit 기반 흐름 제어, heartbeat | heartbeat에 **"내가 너에게 보낸 LST 최솟값(pid별 압축)"**을 실어 상대의 GC 워터마크 계산에 제공 |
| receiver/applier | 프레임 디코드 → 로컬 master로 XDR 적용(packed src, floor, void_time) | 자체 wire codec과 경량 tender. 적용이 커밋(복제 포함)된 뒤에만 ack. 28은 성공으로 처리 |
| LST manager | `LST = min(pending lut) − 1`, 비었으면 `feed_hw − delay` | 1s 주기로 `_asxdr` set에 (dc, ns, pid) 레코드를 쓴다(복제됨). 60s 주기로 global min을 SMD에 기록 |
| GC coordinator | `global_safe = min(로컬 out LST 전체, 피어가 보고한 in LST 전체)` | `asxdr-safe-lut` info 호출. 피어와의 연결이 끊기면 값이 동결된다(안전한 쪽으로) |
| recovery scheduler | interleaved(N 제한) / parallel(threads) | partition scan 결과를 일반 ship 경로에 투입. 완료 후 LST 전진 |
| admin | DC/ns add·remove, `rewind=N|all`, pause, `dc-state` 덤프 | HTTP/gRPC + CLI. 설정은 YAML(EE 파라미터 이름 차용) |
| metrics/logs | EE와 같은 이름(`aerospike_xdr_lag` 등, 라벨 dc/ns) + ticker 로그 | 공식 대시보드와 알람 재사용 |

### C5. 데몬 간 프로토콜(초안)

프레임은 `u32 len | u8 type | u64 stream_seq | payload` 형식이다. 타입은 `HELLO`(cluster-id, src-id, 버전, 기능 비트), `BATCH`(ns, pid, records[]), `ACK`(stream_seq까지 누적 + 레코드별 실패 목록), `HEARTBEAT`(시각, pid별 out-LST 요약, 자기 src-id), `ADMIN`(rewind 요청 등)이다. 레코드는 `digest(20), set, [key], rec_lut, void_time_abs, F?, bins[]{name, ver(lut40|src8), particle_type, value | tomb}` 구조다. 수신 측은 이를 §C3의 확장 as_msg(INFO1_XDR + field 14 + `XDR_META` + op `has_lut`/packed src)로 바꿔 로컬 master에 보낸다. HELLO에서 src-id가 겹치면 연결을 거부한다(src-id 고유성 강제). 자기 src-id로 서명된 bin이 들어오면 루프 경보로 폐기한다.

### C6. 단계별 계획

공수는 C 서버 개발자 1명과 데몬 개발자 1~2명을 가정한 **[추정]**이다.

| 단계 | 기간(추정) | 산출물 | 수용 기준 |
|---|---|---|---|
| **P0 테스트베드·기준선** | 2주 | 2-DC docker compose(DC당 CE 3노드 RF2, memory와 SSD 파일 백엔드 각 1구성), WAN 브리지(tc netem 지연·손실·차단), chrony와 libfaketime, 워크로드 생성기(충돌 집중 키공간, bin·삭제·TTL 혼합), 1차 수렴 검사기(일반 scan 비교) | 버튼 하나로 전체 기동. netem 시나리오 5종 재현. 패치 없는 CE에서 수렴 검사기가 "불일치"를 정확히 검출 |
| **P1 bin 메타·병합·HLC·와이어** | 5~6주 | §C3의 P1 행 전부. 단위 테스트, 수작업 XDR 메시지 도구 | **순열 속성 테스트**: 무작위 연산 집합의 모든 적용 순서 → 동일 상태(10⁶ 케이스). flat round-trip. replica와 migration 후 bin 메타 보존. 메타 read 정확성. bin 메타 오버헤드로 인한 쓰기 처리량 저하 ≤ 10%(목표) |
| **P2 삭제 = cemetery, tombstone GC(memory)** | 5~6주 | convert_to_write 삭제, record tombstone 전 경로, delete floor, memory tomb raider, safe-LUT SMD | 삭제 후 read, scan, query, sindex, set count, UDF가 not-found 의미를 유지. migration과 노드 재가입 후 tombstone 보존. safe-LUT 미달이면 GC 0건, 도달하면 회수 |
| **P3 변경 ring·pull API·메타 scan** | 4주 | 자체 `xdr_ext.c`, type-5 pull, 메타 partition scan, ring 지표 | 쓰기 누락 0(feed seq 연속성 검사). overflow 시 `lost_upto_lut`이 정확히 상승. prole ring 유지. 재기동 후 `∞`. pull API는 loopback 외 거부 |
| **P4 데몬 MVP(2-DC 양방향)** | 8~10주 | ownership, FSM, shipper, transport, applier, LST(`_asxdr` set), recovery, rewind, 기본 지표 | 정상 부하(예: DC당 50k w/s)에서 lag p99 < RTT + period + 1s. 24h 혼합 워크로드 후 **수렴 검사 불일치 0**. "최신 쓰기 손실" 0(§C7 오라클). 데몬 kill -9 후 자동 복구 |
| **P5 장애 내성·SSD·운영성** | 6~8주 | 인계와 반납 경합 처리, SSD cenotaph tomb raider, cold start 부활 테스트, set 필터, 동적 설정, `dc-state`, Grafana와 알람, 운영 런북 | §C7 장애 매트릭스 전 항목 통과. cold start 후 삭제 부활 0. 1시간 WAN 단절 후 자동 수렴. AER-6898형 역할 전환 테스트 1,000회 무결 |
| **P6 확장(선택)** | 지속 | 3+ DC mesh, truncate 전달, expression 필터, batch 적용, anti-entropy(Merkle) 점검·복구 도구, CRDT 카운터 | 단계별로 별도 정의 |

### C7. 테스트 전략

**테스트베드**는 docker compose로 `dc1`과 `dc2` 네트워크를 분리하고, 그 사이를 WAN 브리지 컨테이너로 잇는다. 브리지에서 `tc netem`(30~150ms, 손실 0.1~5%, 재정렬)과 iptables 차단을 건다. 노드마다 asd와 `asxdrd`를 같은 network namespace(사이드카)에 둔다. 시계는 chrony를 끈 노드에 libfaketime으로 오프셋과 점프를 주입한다. **수렴 검사기**는 두 DC를 partition 단위로 메타 scan해 (digest → live 여부, bins{name → (ver, value hash)}, F, void_time)을 비교한다. 비교 전에 "양쪽 데몬의 in_queue = in_progress = 0이고 LST ≥ 쓰기 종료 시각"을 확인해 정지 상태를 판정한다. 불일치는 원인 분류(누락, 부활, 값 차이, 메타 차이)와 함께 보고한다. **"최신 쓰기 손실" 오라클**은 이렇게 동작한다. 워크로드가 성공 응답을 받은 쓰기 중 표본에 대해 즉시 메타 read로 부여된 `(lut, src)`를 기록한다. 최종 상태의 각 bin은 해당 bin에 대해 기록된 최대 버전 쓰기의 값(또는 tombstone)과 같아야 한다. 같지 않으면 위반이다. 이 오라클로 "동시 수정이 사라지지 않고 최신이 이긴다"는 사용자 요구 (4)를 직접 검증할 수 있다.

**장애 주입 매트릭스**(각 항목에서 수렴 검사와 오라클 통과가 기준):

| 범주 | 시나리오 |
|---|---|
| WAN | 단절 1분 / 1시간 / 12시간, 비대칭 단절, 지연 급변, 대역폭 제한 |
| 데몬 | kill -9(송신, 수신 각각), 무한 정지(SIGSTOP), 재시작 폭주, 설정 오류(src-id 충돌) |
| 서버 | 노드 kill, cold restart(memory와 SSD), 노드 추가·제거 중 migration, master 반납 중 in-flight, 롤링 재시작 |
| ring | 아주 작은 ring(1024)으로 overflow 폭주, hot key 10k w/s |
| 시계 | ±2s 고정 skew, +5min 점프 후 복귀, 느린 drift, 동률 lut 강제(src 동률 처리 검증) |
| 의미론 | 삭제와 쓰기 교차(같은 bin, 새 bin), replace 교차, UDF, TTL 경계(만료 직전 연장), 대용량 레코드(목적지 제한 초과 → abandoned), rewind 중 쓰기 |
| GC | 한 DC 장기 단절 중 tombstone 누적 → 복구 후 GC 재개, safe-LUT 역행 시도 거부 |

### C8. 주요 위험과 대응

| 위험 | 영향 | 대응 |
|---|---|---|
| CE에 tombstone을 도입하면서 숨은 공용 경로 결함 | 삭제 의미 붕괴, 크래시 | 공용 코드가 이미 tombstone을 인지한다는 사실(A7)에 기대되, P2에 전 경로 회귀 테스트를 둔다. memory 엔진부터 출시 |
| SSD cold start 부활(CE에는 fast restart가 없다 **[확인 필요]**) | 삭제된 레코드 복귀 | tombstone을 디스크에 영속하고, cenotaph 방식 tomb raider를 쓴다. 완료 전에는 SSD XDR ns를 출시하지 않는다 |
| 시계 이상(미래 LUT 전파) | 모든 버전이 앞당겨짐, 동률 경쟁 편향 | HLC skew 경고와 하드 상한, chrony 상태 지표, 수신 시 `lut > now + hard_skew` 레코드 격리 |
| 데몬이 노드 단위 SPOF | 해당 partition lag 증가, GC 정지 | systemd 자동 재시작, lag와 데몬 생존 알람. ring overflow 후 recovery로 자기 회복. 이후 피어 인수 검토 |
| 장기 DC 단절로 tombstone 누적 | 메모리와 디스크 압박 | `xdr_bin_cemeteries` 알람. 상한 정책(운영자 확인 후 age-only GC로 전환 + 복구 후 anti-entropy) |
| ring overflow로 recovery 폭주 | IO 급증 | ring 크기 산정 가이드(엔트리 32B × 4096 pid × 깊이), recovery 동시성 제한, 알람(`recoveries` critical) |
| 역할 전환 경합(AER-6898류) | 중복 ship, 누락, 상태 오염 | FSM 반납 절차 명문화와 1,000회 전환 테스트. LST 기록 원자화(조건부 쓰기) |
| 카운터와 CDT 동시 수정 손실 | 애플리케이션 기대와 불일치 | 설계 문서와 SDK 가이드에 DC별 bin 패턴 명시. CRDT 카운터는 P6 |
| loopback API 오용(CE에 인증 없음) | 외부가 ring이나 메타 접근 | 피어 주소 검사(127.0.0.1/UDS). 서비스 포트 노출 정책 |
| 상류 rebase 비용 | 버전 추종 지연 | 패치를 `*_ce.c` 중심으로 국소화, 패치 시리즈와 CI 자동 rebase 테스트 |
| 라이선스(CE 서버는 AGPL로 알려짐 **[확인 필요]**) | 수정본 배포·서비스 시 소스 공개 의무 | 법무 검토. 데몬은 별도 프로세스와 별도 라이선스로 분리 가능한지 확인 |

### C9. 사용자 결정이 필요한 사항

| 결정 | 선택지 | 권고 |
|---|---|---|
| LST 저장소 | (a) 각 XDR ns의 예약 set `_asxdr` (b) SMD 전용 (c) 데몬 로컬 파일 | (a) + global min만 SMD. 이유: 복제와 내구성을 공짜로 얻고, CE ns 2개 제한을 소모하지 않음 |
| `AS_NAMESPACE_SZ 2` | 유지 / 상향 | 메타 ns가 필요 없으면 유지 |
| ship 범위 | 로컬 origin bin 전부 / `lut > LST`인 것만 | `lut > LST − margin`(I3) + rewind 시 전부 |
| 로컬 쓰기 skew 정책 | 항상 수용(HLC) / 하드 상한 초과 시 거부 | 수용 + 60s 하드 상한 |
| void_time 병합 | max-merge / 레코드 최대 버전 쓰기의 값 | max-merge(수렴 보장). TTL 단축 미전파는 문서화 |
| replace | 변환 허용 / EE처럼 금지 | 변환 허용 |
| 장기 단절 시 tombstone | 무기한 보존 / 상한 후 age-only | 무기한 + 알람, 수동 전환 |
| v1 스토리지 | memory만 / memory+SSD | memory 먼저(P4), SSD는 P5 |
| 토폴로지 | 2-DC 전용 / N-DC mesh | v1은 2-DC, 프로토콜은 N-DC를 가정 |
| 만료·eviction | eviction 금지 강제 / 경고만 | XDR ns에서 eviction 설정 시 기동 거부 |
| ring pull API | type-5 훅 / info 명령 / 공유메모리 | type-5 훅(이미 dispatch됨). 공유메모리는 성능 이슈가 생기면 |
| 데몬 언어 | Go / Rust / C | Go 또는 Rust(자체 wire codec 필수, 공개 클라이언트가 has_lut 미지원) |

---

## Part D. 구현 결과: 계획 대비 변경 (2026-12-08, 8.1.2.5-4 기준)

구현은 CE 8.1.2.5(`36bd2daa`)를 기준으로 끝났다. 검증 결과는 다음과 같다.
- 단일 노드 베드 테스트 57개, 클러스터 베드(DC당 3노드, RF 2)와 6노드 베드 테스트 63개, 10노드 베드(DC당 10노드, namespace 3개 — CE 제한 밖) 테스트 65개를 통과했다(전체 77개).
- ASan/UBSan/LSan, TSan으로 빌드한 데몬으로 같은 스위트를 두 베드에서 돌려 보고가 없었다.
- 실제 75초 단절과 압축된 장시간 단절 시험에서 수렴했다.
- 쓰기 중에 장애를 무작위로 넣고 오라클로 판정하는 혼돈 테스트, 이전 릴리스에서의 롤링 업그레이드, 데이터 파일 호환 시나리오를 통과했다. 이 검증은 `./verify.sh full` 하나로 다시 돌릴 수 있다(README 2.1절).
- ubuntu22.04/24.04, debian12, el9 패키지를 만들었다.

설계 세부는 [`docs/DESIGN.ko.md`](../docs/DESIGN.ko.md)에 있다.

### D1. C9 결정의 최종값

| 결정 | 계획(C9 권고) | 구현 |
|---|---|---|
| LST 저장소 | 예약 set `_asxdr` + global min은 SMD | 예약 set **`_ce_xdr`**만 쓴다(노드별 bin). SMD는 쓰지 않는다. |
| `AS_NAMESPACE_SZ` | 유지 | 8.1.2.5-4에서 **CE 빌드 제한을 풀었다**: `AS_NAMESPACE_SZ` 2 → 32, `AS_CLUSTER_SZ` 8 → 256, 노드당 저장 용량 제한(5 TiB ÷ 8) 없음. XDR 진행 저장소는 여전히 같은 ns의 `_ce_xdr`를 쓴다. |
| ship 범위 | 로컬 origin bin 중 `lut > LST − margin` | 기본으로 레코드의 **모든 bin**을 보낸다. 수신 측 stamp 비교로 걸러진다. 한쪽에서 만료된 레코드를 복원하려면 전체 상태가 필요하기 때문이다. `ship-local-bins-only true`로 계획대로 바꿀 수 있다. |
| 로컬 쓰기 skew | 수용 + 60초 하드 상한 | 그대로 |
| void_time 병합 | max-merge(TTL 단축 미전파를 문서화) | **레코드 LUT 기준 LWW**(동률만 max-merge). 장시간 단절 시험에서 TTL 단축이 전파되지 않아 TTL 불일치가 생겨 바꿨다. |
| replace | 변환 허용 | 그대로("전체 tombstone + 새 bin") |
| 장기 단절 시 tombstone | 무기한 보존 + 알람 | 그대로(`tombstones` 지표, `CeXdrSafePointStuck` 알림) |
| v1 스토리지 | memory 먼저 | memory와 영속 구성(`device`, memory + file) 모두 지원한다(8.1.2.5-3). cold start에서 XDR 상태(XDR 쓰기 여부, cemetery)를 파일에서 되살린다. cenotaph 방식 tomb raider(디스크 스캔)는 구현하지 않았다. cemetery는 safe point 뒤 인덱스에서 지우고, 그 뒤의 cold start 부활은 한계로 남는다(README 6장). |
| 토폴로지 | 2-DC, 프로토콜은 N-DC 가정 | 그대로(peer 여러 개는 미검증) |
| eviction | 설정 시 기동 거부 | 그대로 |
| ring pull API | type-5 훅 | 그대로. 명령은 PULL, READ_META, SCAN, SET_SAFE_LUT, STATUS, CLUSTER 6종 |
| 데몬 언어 | Go 또는 Rust | **C++17**(사용자 결정), 외부 의존성 없음 |

### D2. 구조가 바뀐 부분

| 항목 | 계획 | 구현 | 이유 |
|---|---|---|---|
| 데몬 이름 | `asxdrd` | `aerospike-ce-xdr` | 사용자 결정 |
| 변경 ring | (ns, pid)별, prole에도 유지, `lost_upto_lut ≤ LST`이면 인계 후에도 ring 신뢰 | **namespace당 1개, master 쓰기만** 기록 | 인계 판정 상태 머신 대신 "새 master가 클러스터 floor부터 masters-only SCAN"으로 단순화했다. 정확성은 SCAN이 보장하고, 인계 중에는 LST를 묶어 둔다(hold). |
| 파티션 소유권 | `replicas` info 폴링 | 서버 명령 `CLUSTER`(master 비트맵, succession, 클러스터 키) | info 파싱 없이 한 번에 얻는다. |
| 수신 적용 | 데몬이 클러스터를 tend해서 master로 직송 | 계획대로 master 직송(router: `peers-clear-std` + 노드별 `replicas:max=1`, 1초). master를 모르면 로컬 노드가 proxy | v1은 로컬 노드 경유였다. 6대면 약 5/6이 proxy 홉을 더 거쳐서 바꿨다(DESIGN 8.7). |
| 원격 데이터 유실 감지 | — | 클러스터 epoch(`_ce_xdr`의 create-only 무작위 값) | 노드 epoch을 쓰면 원격 노드 하나가 재시작할 때마다 전량 재전송이 일어났다. |
| 떠난 노드 | — | `departed-safe-grace-ms`(60초) 동안 safe point에, `departed-retain-ms`(1시간) 동안 복구 floor에 반영 | 노드 제거와 node-id 변경에서 safe point가 영원히 멈추지 않게 하면서, 그 노드가 못 보낸 변경은 덮는다. |
| 클러스터 내부 충돌 해소 | — (순정 기본값 `generation`) | XDR ns는 `last-update-time` 고정 | 영속 노드가 옛 사본을 들고 복귀하면 삭제 → 회수 → 재생성된 레코드를 generation으로 덮어썼다(클러스터 시험에서 발견). |
| 큰 레코드 | — | READ_META 응답 예산과 in-flight 바이트 상한 | 레코드 수로만 끊으면 큰 레코드에서 전송이 멈췄다. |
| XDR 적용 LUT | `max(now, lut+1, max incoming lut)` | `max(old_lut, max bin stamp, 원본 rec-lut)`(도착 시각을 쓰지 않음) | 클러스터 시험에서 TTL LWW 비교가 전송 지연에 좌우되는 문제를 발견했다. |
| WAN 계층 | mTLS 1.3, zstd, 다중 스트림, credit 흐름 제어 | TLS 1.3 — DC 쌍별 사전 공유 키(PSK + ECDHE) 기본, 인증서 방식 선택(인증한 키·인증서를 HELLO의 DC와 결합), 관리 포트 분리, IP 제한은 서버 방화벽, 연결별 zstd 스트림, `peer-streams` 다중 스트림 + 전역 FIFO ack, 프로토콜 v3(varint), **delta**(LST + ack 캐시, 없는 레코드는 need-full로 전체 재전송) | 바다 건너 IDC 간 운용 요구로 추가했다(DESIGN 8장). 흐름 제어는 `max-inflight-batches` 창으로 대신한다. |
| 운영 API | rewind, DC add/remove, `dc-state`(HTTP/gRPC) | `--stats`, `--pause`(관리 포트), Prometheus `/metrics`, 알림 규칙 15개, Grafana | rewind와 동적 DC 변경은 미구현이다. |
| 메트릭 이름 | EE와 같은 이름 | `aerospike_ce_xdr_*`(라벨 dc/namespace/node/peer) | EE 지표와 의미가 다르다(클러스터 LST, handoff 등). 섞이지 않게 접두사를 분리했다. |
| 배포 | — | deb/rpm 패키지(`aerospike-ce-xdr-server`가 stock을 대체), GitHub Release 자동화. 버전은 CE 버전 하나 | 사용자 요구 |

### D3. 아직 하지 않은 것 (Part C 대비)

- cenotaph 방식 tomb raider(회수된 cemetery는 cold start에서 옛 사본을 가리지 못한다. README 6장)
- rewind와 동적 DC 추가·제거
- set/bin/expression 필터
- truncate 전달
- batch 적용
- CRDT 카운터
- 인증서 방식의 폐기 확인(CRL/OCSP)
- 3개 이상 DC 시험
- 6대 이상 클러스터 시험

---

## Conclusion

EE를 분석해서 얻은 가장 큰 수확은 "무엇을 베끼지 않아도 되는가"를 분명히 알게 된 것이다. EE XDR의 정확성은 큐나 스레드 모델이 아니라 **"LUT > LST" 스캔 불변식과 (LUT, src-id) bin LWW**라는 두 개의 작은 수학에 달려 있다. 나머지(DC thread, 압축, tender, SC 대기, 버전 정책)는 성능이나 부가 기능이다. 그래서 shipping을 데몬으로 옮겨도 정확성 비용은 거의 없다. 정확성의 핵심은 서버에 남는 세 가지, 즉 bin 메타 병합, cemetery 삭제, ring 워터마크에 있고, CE 소스는 이 셋의 훅과 저장 형식을 이미 품고 있다. EE의 공개 설계에서 확인된 약점도 우리 설계에 반영했다. expunge 삭제의 수렴 비보장, 들어오는 lag를 시간으로만 막는 tombstone GC, 로컬 쓰기의 clock-skew 거부가 그것이다. 각각을 cemetery 일반화, 양방향 워터마크 GC, HLC로 바꾸면 사용자 요구 (3)과 (4)에 EE보다 엄격한 답을 줄 수 있다.

반대로 바뀌지 않는 한계도 분명하다. bin 단위 LWW는 같은 bin에 대한 진짜 동시 쓰기, 카운터, CDT에서 한쪽을 버린다. 이것은 구현 결함이 아니라 의미론의 선택이다. generation은 어떤 설계로도 DC 간에 같아지지 않는다. 따라서 성패는 코드보다 두 가지에 달려 있다. 하나는 애플리케이션이 "bin = 충돌 단위"라는 계약을 받아들이게 하는 것이고, 다른 하나는 P0에서 만드는 **수렴 검사기와 최신 쓰기 오라클**이 매 단계의 판정 기준이 되는 것이다.
