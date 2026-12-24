#!/usr/bin/env bash
#
# probe-freeze-pollrate.sh — **i2c 폴링 빈도가 동결을 억제하는가**를 가른다.
#
# 왜 이 시험이 필요한가
#   같은 조건(통제 config, exp=2000, ch2+ch3 듀얼와이드 640x360@120, 창 90s)에서
#     1초 폴링:  forensics 2/6 + exposure 2000갈래 1/5 = **3/11 동결**
#     20ms 폴링: fastsample **0/8 동결**
#   8회 연속 무동결은 27% 가정 하에서 확률 약 9% — 아주 이상하진 않지만,
#   **50Hz 폴링이 i2c 트래픽을 초당 1회에서 50회로 늘린 새 변수**라는 점을 배제할 수 없다.
#   억제가 사실이라면 그 자체가 "i2c 접근이 AP1302 타이밍에 관여한다"는 강한 단서이고,
#   억제가 아니라면 fastsample 의 0/8 은 우연이므로 고속 관측을 계속 밀어붙일 수 있다.
#
# 설계 (2 갈래 x ROUNDS 회, 교차 배치)
#   slow : i2c 를 50샘플(1초)마다  <- 동결이 관측됐던 조건
#   fast : i2c 를 매 샘플(20ms)마다 <- 동결이 안 나온 조건
#   **루프는 두 갈래 모두 20ms 로 동일하게 돈다.** IRQ 도 두 갈래 모두 5샘플(100ms)마다 읽는다.
#   bash 루프 구조·IRQ 접근·판정 로직은 같지만 read_pair 호출은 i2c 트랜잭션과 helper process
#   실행·스케줄링 부하를 함께 바꾼다. 따라서 순수 i2c 효과가 아니라 **계측 경로 빈도 효과**를 본다.
#   동결 판정도 두 갈래 모두 IRQ 기준(3회 연속 증분 0 = 300ms)으로 동일하다.
#
# 확정된 배경 (fast_20260907_113226, 8/8 재현)
#   정상 동작 중에도 프레임시간 이탈이 분당 30~50회 일어나고 33/35 가 20ms 안에 복귀한다
#   (최장 60ms). 이탈 정점은 15,400~18,000us(56~65fps)로 동결 착지값과 같은 영역이다.
#   평균은 8,388us(σ383)라 1초 간격으로는 이 이탈이 보이지 않는다.
#
# 사용법: SAMPLES_SEC=90 ROUNDS=10 ./probe-freeze-pollrate.sh
#
set -u

CAM=/root/camtest
RESET="$CAM/cam_hard_reset.sh"
# gstApp 이 읽는 병합 문서. 생산자 입력(/root/shared_v/edgeconf_pim.json)을 고쳐도
# 이 스크립트는 cam-operate 를 멈춘 채 돌아 반영되지 않는다 (이슈 #113).
# 두 층의 관계와 근거: docs/FPS_MEASUREMENT_SCENARIO.md §8.1
CONF=/run/pim-camera/config/pim_runtime.json
# 서비스가 멈추면 systemd 가 RuntimeDirectory 를 지우므로 쓰기 전마다 되살린다.
# 같은 디렉터리 임시 파일 + mv 로 발행한다(생산자 write_json_atomic 과 같은 원자성).
# install -d 가 아니라 mkdir -p -m 인 이유, 경로 형태와 파일 종류를 먼저 보는 이유는
# 같은 문서 §8.2. 이 정의는 13 벌이 바이트 동일해야 한다(게이트가 검사한다).
# shellcheck disable=SC2174  # 기본 CONF 기준이다 — RUNTIME_CONF 로 더 깊은 경로를 주면 중간 요소는 -m 을 못 받고 umask 를 따른다(docs §8.2 실측)
put_conf() { case $CONF in /*/*/*) ;; *) echo "!! CONF 가 /a/b/c 형태가 아니다: $CONF" >&2; return 1;; esac; if [ -L "$CONF" ] || { [ -e "$CONF" ] && [ ! -f "$CONF" ]; }; then echo "!! $CONF 가 정규 파일이 아니다 - 쓰지 않는다" >&2; return 1; fi; if mkdir -p -m 0750 "${CONF%/*/*}" "${CONF%/*}" && cp -f "$1" "$CONF.tmp.$$" && chmod 0640 "$CONF.tmp.$$" && mv -f "$CONF.tmp.$$" "$CONF"; then return 0; fi; rm -f "$CONF.tmp.$$"; echo "!! config 쓰기 실패: $1 -> $CONF" >&2; return 1; }
OUT=/root/fpsmeas
BACKUP="$OUT/pim_runtime.orig.json"
BIN="$OUT/capapp"
SAMPLES_SEC=${SAMPLES_SEC:-90}
ROUNDS=${ROUNDS:-10}
I2C_EVERY_SLOW=${I2C_EVERY_SLOW:-50}   # 50샘플 = 1초
IVL_US=${IVL_US:-20000}          # 20ms = 50Hz
IRQ_EVERY=${IRQ_EVERY:-5}        # 5샘플(100ms)마다 IRQ
EXPCTL=${EXPCTL:-2000}
BPSCTL=${BPSCTL:-4096}
NPROC=$(nproc)

BUS=1; DEV=1-0048; A_ADDR=0x11; B_ADDR=0x12; CSI_IRQ=32e40000.csi

STAMP=$(date +%Y%m%d_%H%M%S)
LOG="$OUT/poll_$STAMP.log"
DUMP="$OUT/poll_${STAMP}_dumps.txt"
SUM="$OUT/poll_${STAMP}_summary.csv"
log() { echo "$*" | tee -a "$LOG"; }
dmp() { echo "$*" >>"$DUMP"; }

[ -e "$BACKUP" ] || { echo "백업 없음: $BACKUP"; exit 2; }
[ -x "$RESET" ] || { echo "리셋 스크립트 없음: $RESET"; exit 2; }
ORIG_MD5=$(md5sum "$BACKUP" | awk '{print $1}')
# 없는 채로 읽으면 md5 가 빈 문자열이 되어 표류 검사가 "live != backup" 이라는
# 엉뚱한 원인을 댄다. $CONF 의 수명은 같은 문서 §8.2 참조.
[ -e "$CONF" ] || { echo "병합 문서 없음: $CONF — cam-operate 를 먼저 기동할 것"; exit 2; }
LIVE_MD5=$(md5sum "$CONF" | awk '{print $1}')
# config 를 실제로 덮어쓰기 전에는 복원하지 않는다(중단이 정상 config 를 되돌리면 안 된다).
CONF_DIRTY=0
# 이 실행이 시작된 시각. 녹화 삭제를 이 시점 이후 파일로만 한정한다
# (고정 10분 창은 직전 운영 녹화까지 지웠다).
RUN_T0=$(date +%s)
# 백업은 아무 스크립트도 갱신하지 않으므로, live 가 백업과 다르면 그 사이 운영 설정이 바뀐
# 것이다. 그대로 진행하면 복원이 그 변경을 조용히 되돌린다. 복원 후 md5 검사는 복사본을
# 자기 원본과 비교하는 것이라 이 위험을 구조적으로 탐지하지 못한다.
if [ "$LIVE_MD5" != "$ORIG_MD5" ]; then
	if [ "${ALLOW_CONF_DRIFT:-0}" = "1" ]; then
		echo "경고: live($LIVE_MD5) != 백업($ORIG_MD5) — ALLOW_CONF_DRIFT=1 로 진행합니다."
		echo "      복원 시 현재 운영 설정이 백업 시점으로 되돌아갑니다."
	else
		echo "중단: live config 가 백업과 다릅니다."
		echo "  live  =$LIVE_MD5  ($CONF)"
		echo "  backup=$ORIG_MD5  ($BACKUP)"
		echo "  앞선 회차가 남긴 시험 config 일 수 있습니다. 되돌아가도 좋다면"
		echo "  ALLOW_CONF_DRIFT=1 로 다시 실행하세요(측정 뒤 백업 내용으로 복원됩니다)."
		echo "  백업을 live 로 덮지 마세요 - 이후 회차가 그것을 '원본' 으로 발행합니다."
		exit 2
	fi
fi
WAS=0
systemctl is-active --quiet cam-operate.service && WAS=1
ORIG_EN2=$(cat /sys/bus/i2c/devices/2-0048/enable 2>/dev/null || echo 0)
ORIG_EN1=$(cat /sys/bus/i2c/devices/1-0048/enable 2>/dev/null || echo 0)

kill_cap() {
	pkill -x capapp 2>/dev/null
	for _ in $(seq 1 15); do pgrep -x capapp >/dev/null || return 0; sleep 1; done
	pkill -9 -x capapp 2>/dev/null
	sleep 2
}

restore() {
	rc=$?
	# 한 trap 에 EXIT/INT/TERM 을 걸었으므로 SIGINT 는 INT 와 EXIT 를 연달아 발화시킨다.
	# 가드가 없으면 복원 본문이 두 번 돈다 - config 두 번 쓰기, cam-operate 두 번 기동,
	# sleep 중복. 재진입은 첫 회차의 rc 를 그대로 물려 즉시 빠진다.
	[ "${RESTORE_ENTERED:-0}" -eq 1 ] && exit "$rc"
	RESTORE_ENTERED=1
	log ""
	log "### 복구"
	kill_cap
	if [ "$CONF_DIRTY" -eq 1 ]; then
		put_conf "$BACKUP"
		NOW=$(md5sum "$CONF" | awk '{print $1}')
		if [ "$NOW" = "$ORIG_MD5" ]; then
			log "  설정 복원 md5 일치 ($NOW)"
		else
			log "  !!! 설정 복원 md5 불일치: $NOW != $ORIG_MD5 — 수동 확인 필요 !!!"
		fi
	else
		log "  설정을 덮어쓴 적이 없어 복원을 생략합니다 (live 유지)"
	fi
	"$RESET" -q >>"$LOG" 2>&1
	sleep 2
	echo "$ORIG_EN2" >/sys/bus/i2c/devices/2-0048/enable 2>/dev/null
	echo "$ORIG_EN1" >/sys/bus/i2c/devices/1-0048/enable 2>/dev/null
	# 시작 시 멈춰 있었으면 기본적으로 그대로 두지만, 그 사실을 눈에 띄게 남긴다.
	# RESTORE_CAM_OPERATE=1 이면 시작 상태와 무관하게 되살린다(run-fps-scenario.sh 와 동일).
	if [ "$WAS" -eq 1 ] || [ "${RESTORE_CAM_OPERATE:-0}" = "1" ]; then
		systemctl start cam-operate.service >>"$LOG" 2>&1
		sleep 12
	else
		log "  !! cam-operate 를 정지 상태로 둡니다 (시작 시에도 정지 상태였음)."
		log "  !! 보드가 녹화하지 않습니다. 되살리려면 RESTORE_CAM_OPERATE=1 또는 수동 기동."
	fi
	log "  cam-operate: $(systemctl is-active cam-operate.service)"
	log "### 로그: $LOG / 덤프: $DUMP"
	exit $rc
}
trap restore EXIT INT TERM

ap_rd() { i2ctransfer -f -y -a "$1" "w2@$2" "$3" "$4" "r$5" 2>/dev/null | sed 's/0x//g' | tr -d ' '; }
now_us() { local t=${EPOCHREALTIME}; echo $(( ${t%.*} * 1000000 + 10#${t#*.} )); }
irq_of() { awk -v d="$1" -v n="$NPROC" '$NF==d{s=0;for(i=2;i<=n+1;i++)s+=$i;print s+0;exit}' /proc/interrupts; }

# 양 채널 TOTAL_FRAME_TIME + FRAME_CNT 를 i2ctransfer **한 번**으로 (실측 3ms)
read_pair() { # 결과: 전역 RA_T RA_C RB_T RB_C (10진), 실패 시 빈 값
	local o
	o=$(i2ctransfer -f -y -a "$BUS" \
		"w2@$AA" 0x00 0xfc r4 "w2@$AA" 0x00 0x02 r2 \
		"w2@$AB" 0x00 0xfc r4 "w2@$AB" 0x00 0x02 r2 2>/dev/null \
		| sed 's/0x//g; s/ //g' | tr '\n' ' ')
	local -a f
	read -ra f <<<"$o"
	if [ ${#f[@]} -ne 4 ]; then RA_T=""; RA_C=""; RB_T=""; RB_C=""; return 1; fi
	RA_T=$((16#${f[0]})); RA_C=$((16#${f[1]:0:2}))
	RB_T=$((16#${f[2]})); RB_C=$((16#${f[3]:0:2}))
	return 0
}

ap_dump() { # $1=bus $2=addr
	printf '    FRAME_CNT=%s ERROR=%s LINE_TIME=%s FRAME_TIME=%s TOTAL=%s CTRL=%s ATOMIC=%s TRIG=%s MAXFPS=%s MISMATCH=%s\n' \
		"$(ap_rd "$1" "$2" 0x00 0x02 2)" "$(ap_rd "$1" "$2" 0x00 0x06 2)" \
		"$(ap_rd "$1" "$2" 0x00 0xd8 4)" "$(ap_rd "$1" "$2" 0x00 0xe0 4)" \
		"$(ap_rd "$1" "$2" 0x00 0xfc 4)" "$(ap_rd "$1" "$2" 0x10 0x00 2)" \
		"$(ap_rd "$1" "$2" 0x11 0x84 2)" "$(ap_rd "$1" "$2" 0x11 0x86 2)" \
		"$(ap_rd "$1" "$2" 0x20 0x20 2)" "$(ap_rd "$1" "$2" 0x61 0x12 2)"
}

dump_all() { # $1=라벨 $2=trial $3=시각us
	dmp ""
	dmp "======== $1  trial=$2  t=$(( $3 / 1000 ))ms  $(date -Is) ========"
	dmp "  [AP1302 A $AA]"; ap_dump "$BUS" "$AA" >>"$DUMP"
	dmp "  [AP1302 B $AB]"; ap_dump "$BUS" "$AB" >>"$DUMP"
	dmp "  [MAX9296] CTRL3=$(ap_rd "$BUS" 0x48 0x00 0x13 1) CSI_EN=$(ap_rd "$BUS" 0x48 0x03 0x13 1) BACKTOP25=$(ap_rd "$BUS" 0x48 0x03 0x20 1)"
	dmp "  prepare: $(cat "/sys/bus/i2c/devices/$DEV/prepare" 2>/dev/null)"
}

# --- 준비 -------------------------------------------------------------------
if systemctl is-active --quiet cam-operate.service; then
	systemctl stop cam-operate.service >>"$LOG" 2>&1; sleep 5
fi
pkill -x killcam 2>/dev/null
sleep 2
# 스테이징 실패를 조용히 넘기면 이전 회차의 낡은 바이너리가 측정된다.
cp /usr/local/bin/gstApp "$BIN" || { echo "중단: 앱 스테이징 복사 실패"; exit 2; }
chmod +x "$BIN" || { echo "중단: 앱 스테이징 chmod 실패"; exit 2; }

log "=== i2c 폴링 빈도 A/B $(date -Is) ==="
log "루프 $((IVL_US/1000))ms 고정, 창 ${SAMPLES_SEC}s, ${ROUNDS}라운드 x (slow|fast) 교차. exp=$EXPCTL, ch2+ch3 듀얼와이드 120fps."
log "IRQ 는 두 갈래 모두 ${IRQ_EVERY}샘플(100ms)마다. i2c 만 slow=${I2C_EVERY_SLOW}샘플 / fast=1샘플."
log ""
: >"$DUMP"

TOTAL_SAMPLES=$(( SAMPLES_SEC * 1000000 / IVL_US ))

run_one() { # $1=arm(slow|fast) $2=trial
	ARM=$1; TR=$2
	if [ "$ARM" = "fast" ]; then I2C_EVERY=1; else I2C_EVERY=$I2C_EVERY_SLOW; fi
	log "=============== $ARM  시도 $TR  (i2c 매 ${I2C_EVERY}샘플 = $(( I2C_EVERY * IVL_US / 1000 ))ms) ==============="
	kill_cap
	systemctl is-active --quiet cam-operate.service && { systemctl stop cam-operate.service >>"$LOG" 2>&1; sleep 5; }

	jq --argjson e "$EXPCTL" --argjson b "$BPSCTL" '
	      def ctl:
	          .vflip=false | .hflip=false | .ae_on=false | .ae_gain=256
	        | .bps=[$b,$b] | .awb="auto"
	        | .led_flash.enable=false | .led_flash.wiper=32 | .led_flash.flash_delay=0
	        | .gop=[30,15] | .profile=[0,0] | .quant=[-1,-1]
	        | .qp_min=[0,0] | .qp_max=[0,0] | .dz_x=32768 | .dz_y=32768;
	      .VHL_CAM.cam_width=640 | .VHL_CAM.cam_height=360 | .VHL_CAM.fps=120
	    | .VHL_CAM.debug_level=5 | .VHL_CAM.queue_tune.enc_stat_sec=1
	    | .VHL_CAM.i2c2.exp_time=$e | .VHL_CAM.i2c1.exp_time=$e
	    | .VHL_CAM.i2c2.dz=100 | .VHL_CAM.i2c1.dz=100
	    | .VHL_CAM.i2c2.crop_enable=false | .VHL_CAM.i2c1.crop_enable=false
	    | .VHL_CAM.i2c2.ch0 |= ctl | .VHL_CAM.i2c2.ch1 |= ctl
	    | .VHL_CAM.i2c1.ch2 |= ctl | .VHL_CAM.i2c1.ch3 |= ctl
	    | .VHL_CAM.i2c2.ch0.enable=false | .VHL_CAM.i2c2.ch1.enable=false
	    | .VHL_CAM.i2c1.ch2.enable=true  | .VHL_CAM.i2c1.ch3.enable=true
	    ' "$BACKUP" >"$OUT/.pr.json" || exit 1
	# 생산자가 아직 살아 있으면 쓰지 않는다 — 발행 문서를 생산자 검증 없이 덮고
	# publish 와 경합한다. 종료코드로 판정하면 안 된다: 비활성도 조회 실패도 non-zero 라
	# 구분되지 않아, 조회가 깨지면 생산자가 도는 중에도 그대로 쓴다(실측 systemd 249 —
	# inactive rc=3, D-Bus 실패 rc=1 이고 후자는 stdout 이 빈다). 상태 문자열로 보고
	# 모르는 상태·조회 실패에서는 중단한다(이슈 #113 PR 리뷰, Codex P1 ②).
	CAM_STATE=$(systemctl is-active cam-operate.service 2>/dev/null); case $CAM_STATE in inactive|failed) ;; *) echo "!! cam-operate 상태가 [${CAM_STATE:-조회실패}] 다 - 시험 config 를 쓰지 않는다" >&2; exit 4;; esac
	# cp 도중 죽어도 복원되도록 쓰기 "전"에 세운다
	CONF_DIRTY=1
	put_conf "$OUT/.pr.json" || exit 2
	UNIQ=$(jq -r '[.VHL_CAM.i2c2.ch0,.VHL_CAM.i2c2.ch1,.VHL_CAM.i2c1.ch2,.VHL_CAM.i2c1.ch3]
	              | map(del(.enable)) | unique | length' "$CONF")
	[ "$UNIQ" = "1" ] || log "  !!! 통제 검증 실패 unique=$UNIQ — 무효 !!!"

	"$RESET" -q >>"$LOG" 2>&1
	sleep 3
	dmesg -C 2>/dev/null

	CSVT="$OUT/poll_${STAMP}_${ARM}_t${TR}.csv"
	echo "t_us,a_total,a_cnt,b_total,b_cnt,csi_d" >"$CSVT"
	AL="$OUT/poll_${STAMP}_app_${ARM}_t${TR}.log"
	setsid "$BIN" -d 5 -m 4 -g 5 </dev/null >"$AL" 2>&1 &
	T0=$(now_us)

	AA="$A_ADDR"; AB="$B_ADDR"
	RA_T=""; RA_C=""; RB_T=""; RB_C=""
	PC=$(irq_of "$CSI_IRQ"); ZERO=0; FROZE=0; STARTED=0; FRZ_US=""
	ADDR_OK=0

	for (( i=1; i<=TOTAL_SAMPLES; i++ )); do
		# 서브셸 없이 시각 계산 — 20ms 예산에서 프로세스 spawn 을 없앤다
		_t=${EPOCHREALTIME}; TS=$(( ${_t%.*} * 1000000 + 10#${_t#*.} - T0 ))

		# read_pair 는 갈래별 주기로만 호출한다. 호출에 수반되는 i2c/helper 부하도 함께 달라진다.
		if (( i % I2C_EVERY == 0 )); then
			if [ "$ADDR_OK" -eq 0 ] && [ "$TS" -ge 8000000 ]; then
				read_pair && ADDR_OK=1
			elif [ "$ADDR_OK" -eq 1 ]; then
				read_pair || true
			fi
		fi

		DC=""
		if (( i % IRQ_EVERY == 0 )); then
			CC=$(irq_of "$CSI_IRQ"); DC=$(( CC - PC )); PC=$CC
			[ "$DC" -gt 0 ] && STARTED=1
			if [ "$STARTED" -eq 1 ] && [ "$FROZE" -eq 0 ]; then
				if [ "$DC" -eq 0 ]; then ZERO=$(( ZERO + 1 )); else ZERO=0; fi
				if [ "$ZERO" -ge 3 ]; then
					FROZE=1; FRZ_US=$TS
					log "  -> 동결 t=$(( TS / 1000 ))ms (A=${RA_T:-?} B=${RB_T:-?} us)"
					dump_all "FREEZE" "$TR" "$TS"
				fi
			fi
		fi

		echo "$TS,${RA_T},${RA_C},${RB_T},${RB_C},${DC}" >>"$CSVT"

		_t=${EPOCHREALTIME}
		SLP=$(( T0 + i * IVL_US - ( ${_t%.*} * 1000000 + 10#${_t#*.} ) ))
		if [ "$SLP" -gt 1000 ]; then
			printf -v _s '%d.%06d' $(( SLP / 1000000 )) $(( SLP % 1000000 ))
			sleep "$_s"
		fi
	done

	if [ "$STARTED" -eq 0 ]; then RES="NO_STREAM"
	elif [ "$FROZE" -eq 1 ]; then RES="동결(t=$(( FRZ_US / 1000 ))ms)"
	else RES="완주"; fi
	NROW=$(( $(wc -l <"$CSVT") - 1 ))
	log "  결과: $RES / 샘플 $NROW 행 / 실효간격 $(awk -v n="$NROW" -v s="$SAMPLES_SEC" 'BEGIN{printf "%.1f", s*1000.0/n}')ms"
	log "  드라이버 경고: $(dmesg | grep -icE "max9296.*(warn|err|fail|stale|timeout)" || echo 0)건"
	echo "$ARM,$TR,$RES,${FRZ_US:-},${RA_T:-},${RB_T:-}" >>"$SUM"
	log ""

	kill_cap
	find /dev/shm -name '*.mp4*' -newermt "@$RUN_T0" -delete 2>/dev/null
	sleep 2
}

echo "arm,trial,result,freeze_us,a_total_last,b_total_last" >"$SUM"
for r in $(seq 1 "$ROUNDS"); do
	log "########## 라운드 $r / $ROUNDS ##########"
	run_one slow "$r"
	run_one fast "$r"
done


log "=== 종료 $(date -Is) ==="
