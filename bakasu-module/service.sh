#!/system/bin/sh
# Redmi K40 (alioth / SM8250-AC) ACK 6.18 runtime service script
# Shared by ramdisk/runtime/ and bakasu-module/; keep both copies identical
# (scripts/check-repo.sh verifies this before every build).
# Runs on ACK 6.18 (ext-kgsl + stock SDM Composer). Preserves stock QTI/Xiaomi display services.

# Guard: activate only on ACK 6.18 kernels
case "$(uname -r)" in
    6.18*) ;;
    *) exit 0 ;;
esac

# Guard: do not bring up GPU/Wi-Fi/Modem or hold USB power/control in offline charger mode
case "$(cat /proc/cmdline 2>/dev/null)" in
    *androidboot.mode=charger*) exit 0 ;;
esac

# Atomic single-run lock per boot (prevents double execution)
mkdir /dev/.alioth_svc_lock 2>/dev/null || exit 0

LOG=/data/local/tmp/alioth_runtime_svc.log
echo "=== alioth_ack618 runtime service.sh on $(uname -r) ===" > "$LOG"
chmod 0644 "$LOG" 2>/dev/null || true
log_sync() { echo "$1" >> "$LOG"; sync 2>/dev/null || true; }

# Keep DWC3 USB runtime PM awake early so ADB stays connected during boot
keep_usb_awake() {
    for udev in /sys/bus/platform/devices/a6f8800.usb /sys/bus/platform/devices/a600000.dwc3 /sys/bus/platform/devices/88e3000.phy; do
        [ -w "$udev/power/control" ] && echo on > "$udev/power/control" 2>/dev/null || true
    done
}
keep_usb_awake

# Wait for sys.boot_completed=1 (bounded to 60s)
for _t in $(seq 1 30); do
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] && break
    sleep 2
done

log_sync "[STEP] sys.boot_completed=$(getprop sys.boot_completed 2>/dev/null)"

# Stop FastRPC spammers & downstream-only crash-looping daemons on mainline ACK 6.18
# Prevents 25ms restart loops (sscrpcd/cdsprpcd/adsprpcd), QSEECOM featenabler churn,
# /dev/ipa & millet netlink crash loops, CPU burn, and logcat/dmesg ring-buffer flooding.
for _asvc in vendor.adsprpcd vendor.adsprpcd_audiopd vendor.cdsprpcd              vendor.msm_irqbalance feature_enabler_client citsensor-hal-1-1              millet_monitor vendor.dataqti mi_ric_run; do
    if [ -n "$(getprop "init.svc.$_asvc" 2>/dev/null)" ]; then
        setprop ctl.stop "$_asvc" 2>/dev/null || true
    fi
done
if [ ! -c /dev/sdsprpc-smd ] && [ ! -c /dev/adsprpc-smd ]; then
    if [ -n "$(getprop init.svc.vendor.sensors 2>/dev/null)" ]; then
        setprop ctl.stop vendor.sensors 2>/dev/null || true
    fi
fi

# Restore FPC side fingerprint vendor property & restart vendor.fps_hal if needed
if [ "$(getprop ro.hardware.fp.vendor 2>/dev/null)" = "fpc" ]; then
    if [ "$(getprop persist.vendor.sys.fp.vendor 2>/dev/null)" != "fpc" ]; then
        setprop persist.vendor.sys.fp.vendor fpc 2>/dev/null || true
        log_sync "[STEP] Restored persist.vendor.sys.fp.vendor=fpc; restarting vendor.fps_hal"
        setprop ctl.restart vendor.fps_hal 2>/dev/null || true
    fi
fi

# Post-boot MGLRU, uclamp, FastRPC symlinks, and CS35L41 speaker mixer init
[ -w /sys/kernel/mm/lru_gen/enabled ] && echo y > /sys/kernel/mm/lru_gen/enabled 2>/dev/null || true
[ -w /dev/cpuctl/top-app/cpu.uclamp.latency_sensitive ] && echo 1 > /dev/cpuctl/top-app/cpu.uclamp.latency_sensitive 2>/dev/null || true
[ -w /dev/cpuctl/top-app/cpu.uclamp.min ] && echo 25 > /dev/cpuctl/top-app/cpu.uclamp.min 2>/dev/null || true
[ -w /dev/cpuctl/foreground/cpu.uclamp.latency_sensitive ] && echo 1 > /dev/cpuctl/foreground/cpu.uclamp.latency_sensitive 2>/dev/null || true
[ -w /dev/cpuctl/background/cpu.uclamp.max ] && echo 50 > /dev/cpuctl/background/cpu.uclamp.max 2>/dev/null || true

# Bring up QCA6390 Wi-Fi (ath11k_pci) + factory MAC + wlan.driver.status after boot_completed
# (SDX55M loads via embedded mhi_pci_generic.ko in post-fs-data.sh; slpi/cdsp remain deferred)
(
    if [ -d /sys/bus/pci/devices/0000:01:00.0 ] && [ ! -d /sys/class/net/wlan0 ]; then
        [ -e /sys/bus/pci/drivers/ath11k_pci/0000:01:00.0 ] && \
            echo 0000:01:00.0 > /sys/bus/pci/drivers/ath11k_pci/unbind 2>>"$LOG" || true
        sleep 1
        echo 0000:01:00.0 > /sys/bus/pci/drivers/ath11k_pci/bind 2>>"$LOG" || true
        echo "post-boot ath11k_pci bind triggered" >> "$LOG"
        for _w in $(seq 1 15); do
            [ -d /sys/class/net/wlan0 ] && break
            sleep 1
        done
    fi

    if [ -d /sys/class/net/wlan0 ]; then
        RAW_MAC=$(sed -n 's/^wlan0=\([0-9a-fA-F]\{12\}\).*/\1/p' /mnt/vendor/persist/wlan_mac.bin 2>/dev/null | head -n 1)
        if [ -n "$RAW_MAC" ]; then
            FMT_MAC=$(echo "$RAW_MAC" | sed 's/\(..\)\(..\)\(..\)\(..\)\(..\)\(..\)/\1:\2:\3:\4:\5:\6/')
            ip link set wlan0 address "$FMT_MAC" 2>>"$LOG" || true
            echo "wlan0 MAC set from persist" >> "$LOG"
        fi
        setprop wlan.driver.status ok 2>>"$LOG" || true
        echo "wlan0 ready: $(ip link show wlan0 2>/dev/null | tr '\n' ' ')" >> "$LOG"
    fi
) &

# Start ADSP remoteproc after /vendor/firmware_mnt is mounted (using stock
# adsp@8bb00000 PIL layout). Create /data/local/tmp/disable_adsp to opt out.
# Retries handle transient TZ PIL -22 contention during early QSEECOM TA loads.
(
    if [ -e /data/local/tmp/disable_adsp ]; then
        log_sync "[STEP] ADSP skipped (/data/local/tmp/disable_adsp present)"
        exit 0
    fi
    sleep 12
    ADSP_ONLINE=0
    for rp in /sys/class/remoteproc/remoteproc*; do
        [ -r "$rp/name" ] || continue
        if [ "$(cat "$rp/name" 2>/dev/null)" = "adsp" ]; then
            for _try in 1 2 3 4 5 6 7 8; do
                if [ "$(cat "$rp/state" 2>/dev/null)" = "running" ]; then
                    ADSP_ONLINE=1
                    break
                fi
                if [ -r /vendor/firmware_mnt/image/adsp.mdt ]; then
                    mkdir -p /dev/alioth_fw 2>/dev/null || true
                    for _afw in /vendor/firmware_mnt/image/adsp.mdt /vendor/firmware_mnt/image/adsp.b*; do
                        [ -r "$_afw" ] || continue
                        ln -sf "$_afw" "/dev/alioth_fw/$(basename "$_afw")" 2>/dev/null || true
                    done
                    [ -w /sys/module/firmware_class/parameters/path ] && \
                        echo /dev/alioth_fw > /sys/module/firmware_class/parameters/path 2>/dev/null || true
                fi
                log_sync "[STEP] starting ADSP remoteproc ($rp) try=$_try"
                echo start > "$rp/state" 2>>"$LOG" || true
                _st=$(cat "$rp/state" 2>/dev/null)
                log_sync "[STEP] ADSP remoteproc ($rp) try=$_try state=$_st"
                if [ "$_st" = "running" ]; then
                    ADSP_ONLINE=1
                    break
                fi
                sleep 3
            done
            if [ "$ADSP_ONLINE" -eq 1 ]; then
                for _a in 1 2 3 4 5 6 7 8 9 10 11 12; do
                    if grep -q '[0-9]' /proc/asound/cards 2>/dev/null; then
                        log_sync "Soundcard online after ADSP boot: $(cat /proc/asound/cards 2>/dev/null | tr '\n' ' ')"
                        if command -v tinymix >/dev/null 2>&1; then
                            tinymix 'TERT_TDM_RX_0 Audio Mixer MultiMedia1' 1 2>>"$LOG" || true
                            tinymix 'PCM Source' 'ASP' 2>>"$LOG" || true
                            tinymix 'RCV PCM Source' 'ASP' 2>>"$LOG" || true
                            tinymix 'Digital PCM Volume' 817 2>>"$LOG" || true
                            tinymix 'RCV Digital PCM Volume' 817 2>>"$LOG" || true
                            tinymix 'Analog PCM Volume' 17 2>>"$LOG" || true
                            tinymix 'RCV Analog PCM Volume' 17 2>>"$LOG" || true
                        fi
                        # Restart vendor.audio-hal BEFORE audioserver with a 2s settle window
                        # so AudioPolicyService binds cleanly without -19 NO_INIT or FD leak
                        setprop ctl.stop audioserver 2>/dev/null || true
                        setprop ctl.restart vendor.audio-hal 2>/dev/null || true
                        sleep 2
                        setprop ctl.start audioserver 2>/dev/null || true
                        break
                    fi
                    sleep 1
                done
            fi
            break
        fi
    done

    # Bring up SLPI (Sensors) and CDSP remoteprocs post-boot with automatic trip-guards
    for _rname in slpi cdsp; do
        _dis="/data/local/tmp/disable_${_rname}"
        _trip="/data/local/tmp/.${_rname}_tripped"
        if [ -e "$_dis" ] || [ -e "$_trip" ]; then
            log_sync "[STEP] ${_rname} skipped (disabled or prior trip-guard set)"
            continue
        fi
        for rp in /sys/class/remoteproc/remoteproc*; do
            [ -r "$rp/name" ] || continue
            [ "$(cat "$rp/name" 2>/dev/null)" = "$_rname" ] || continue
            if [ "$(cat "$rp/state" 2>/dev/null)" != "running" ]; then
                if [ -r "/vendor/firmware_mnt/image/${_rname}.mdt" ]; then
                    mkdir -p /dev/alioth_fw 2>/dev/null || true
                    for _rfw in /vendor/firmware_mnt/image/${_rname}.mdt /vendor/firmware_mnt/image/${_rname}.b*; do
                        [ -r "$_rfw" ] || continue
                        ln -sf "$_rfw" "/dev/alioth_fw/$(basename "$_rfw")" 2>/dev/null || true
                    done
                    [ -w /sys/module/firmware_class/parameters/path ] && \
                        echo /dev/alioth_fw > /sys/module/firmware_class/parameters/path 2>/dev/null || true
                fi
                touch "$_trip" 2>/dev/null || true
                sync 2>/dev/null || true
                for _try in 1 2 3 4; do
                    log_sync "[STEP] starting ${_rname} remoteproc ($rp) try=$_try"
                    echo start > "$rp/state" 2>>"$LOG" || true
                    _st=$(cat "$rp/state" 2>/dev/null)
                    log_sync "[STEP] ${_rname} remoteproc ($rp) try=$_try state=$_st"
                    [ "$_st" = "running" ] && break
                    sleep 2
                done
                rm -f "$_trip" 2>/dev/null || true
                sync 2>/dev/null || true
            fi
            break
        done
    done

    for dev in adsprpc-smd adsprpc-smd-secure sdsprpc-smd sdsprpc-smd-secure \
               cdsprpc-smd cdsprpc-smd-secure mdsprpc-smd mdsprpc-smd-secure \
               fastrpc-adsp fastrpc-sdsp fastrpc-cdsp; do
        [ -c "/dev/$dev" ] || continue
        chmod 0666 "/dev/$dev" 2>/dev/null || true
        chcon u:object_r:qdsp_device:s0 "/dev/$dev" 2>/dev/null || true
    done

    # Start Sensors HAL / sscrpcd ONLY if /dev/sdsprpc-smd is actually present
    if [ -c /dev/sdsprpc-smd ]; then
        for _ssvc in vendor.sensors vendor.sensors-hal-2-0-multihal vendor.sensors-hal-2-0; do
            if [ -n "$(getprop "init.svc.$_ssvc" 2>/dev/null)" ]; then
                setprop ctl.restart "$_ssvc" 2>/dev/null || true
                log_sync "[STEP] restarted $_ssvc after SLPI /dev/sdsprpc-smd online"
            fi
        done
    fi
    # Start cdsprpcd ONLY if /dev/cdsprpc-smd is actually present
    if [ -c /dev/cdsprpc-smd ]; then
        if [ -n "$(getprop init.svc.vendor.cdsprpcd 2>/dev/null)" ]; then
            setprop ctl.start vendor.cdsprpcd 2>/dev/null || true
            log_sync "[STEP] started vendor.cdsprpcd after CDSP /dev/cdsprpc-smd online"
        fi
    fi
) &

# Bring up SDX55M 5G modem Mission Mode (AMSS) in background after ADSP is online
# Uses stock /vendor/bin/ks directly (kernel wwan_core.c splits >32 KiB writes natively)
# Stages real UFS EFS partitions (mdm1m9kefs1..3 / modemst1/modemst2/fsg) as read-only
# RAM copies in /dev/alioth_sdx55_ks so real device EFS partitions are never modified.
(
    KS_LOG=/data/local/tmp/alioth_modem_ks.log
    FW_SDX55=/vendor/firmware_mnt/image/sdx55m
    KS_STAGE=/dev/alioth_sdx55_ks
    KS_WORK=/dev/alioth_sdx55_work

    _qrtr_svc=$(getprop init.svc.vendor.qrtr-ns 2>/dev/null || echo "")
    if [ -n "$_qrtr_svc" ] && [ "$_qrtr_svc" != "stopped" ]; then
        setprop ctl.stop vendor.qrtr-ns 2>/dev/null || true
    fi

    # Fallback insmod in case /vendor/firmware_mnt was not yet ready during post-fs-data.sh
    if [ ! -d /sys/bus/pci/drivers/mhi-pci-generic ] && [ -r "$FW_SDX55/sbl1.mbn" ]; then
        mkdir -p /dev/alioth_fw/qcom/sdx55m 2>/dev/null || true
        ln -sf "$FW_SDX55/sbl1.mbn" /dev/alioth_fw/qcom/sdx55m/sbl1.mbn 2>/dev/null || true
        [ -w /sys/module/firmware_class/parameters/path ] && \
            echo /dev/alioth_fw > /sys/module/firmware_class/parameters/path 2>/dev/null || true
        SCRIPT_DIR="${0%/*}"
        for mhi_ko in "$SCRIPT_DIR/mhi_pci_generic.ko" /data/adb/alioth_ack618_rt/mhi_pci_generic.ko /data/adb/modules/alioth_ack618/mhi_pci_generic.ko; do
            if [ -r "$mhi_ko" ]; then
                insmod "$mhi_ko" 2>>"$LOG" && echo "service.sh loaded $mhi_ko" >> "$LOG"
                break
            fi
        done
    fi

    # Camera (camera.ko) and Venus (qcom-venus) run in their own isolated background
    # subshells below so neither can ever stall SDX55M 5G modem bring-up.

    for _m in $(seq 1 60); do
        [ -c /dev/wwan0firehose0 ] && break
        sleep 1
    done
    if [ -c /dev/wwan0firehose0 ] && [ -x /vendor/bin/ks ] && [ -d "$FW_SDX55" ]; then
        mkdir -p "$KS_STAGE" "$KS_WORK" 2>/dev/null || true
        chmod 0755 "$KS_STAGE" "$KS_WORK" 2>/dev/null || true

        for _fw in "$FW_SDX55"/*; do
            [ -e "$_fw" ] || continue
            ln -sf "$_fw" "$KS_STAGE/$(basename "$_fw")" 2>/dev/null || true
        done

        BYNAME=""
        for _cand in /dev/block/bootdevice/by-name /dev/block/platform/soc/1d84000.ufshc/by-name /dev/block/by-name; do
            if [ -d "$_cand" ]; then
                BYNAME="$_cand"
                break
            fi
        done

        stage_efs_copy() {
            _dest="$1"
            shift
            for _src in "$@"; do
                if [ -b "$_src" ] || [ -r "$_src" ]; then
                    rm -f "$_dest" 2>/dev/null || true
                    if dd if="$_src" of="$_dest" bs=1M 2>/dev/null && [ -s "$_dest" ]; then
                        chmod 0444 "$_dest" 2>/dev/null || true
                        echo "staged $_dest from $_src ($(wc -c < "$_dest" 2>/dev/null) bytes)" >> "$KS_LOG"
                        return 0
                    fi
                fi
            done
            return 1
        }

        echo "=== SDX55M kickstart start (byname=${BYNAME:-none}) ===" > "$KS_LOG"
        chmod 0644 "$KS_LOG" 2>/dev/null || true
        if [ -n "$BYNAME" ]; then
            stage_efs_copy "$KS_STAGE/efs1.bin" "$BYNAME/mdm1m9kefs1" "$BYNAME/modemst1" /mnt/vendor/mdm1m9kefs1 || true
            stage_efs_copy "$KS_STAGE/efs2.bin" "$BYNAME/mdm1m9kefs2" "$BYNAME/modemst2" /mnt/vendor/mdm1m9kefs2 || true
            stage_efs_copy "$KS_STAGE/efs3.bin" "$BYNAME/mdm1m9kefs3" "$BYNAME/fsg" /mnt/vendor/mdm1m9kefs3 || true
            stage_efs_copy "$KS_STAGE/efsc.bin" "$BYNAME/mdm1m9kefsc" "$BYNAME/fsc" /mnt/vendor/mdm1m9kefsc || true
        else
            stage_efs_copy "$KS_STAGE/efs1.bin" /mnt/vendor/mdm1m9kefs1 || true
            stage_efs_copy "$KS_STAGE/efs2.bin" /mnt/vendor/mdm1m9kefs2 || true
            stage_efs_copy "$KS_STAGE/efs3.bin" /mnt/vendor/mdm1m9kefs3 || true
            stage_efs_copy "$KS_STAGE/efsc.bin" /mnt/vendor/mdm1m9kefsc || true
        fi

        [ -e /dev/mhi_0306_02.01.00_pipe_2 ] || ln -sf /dev/wwan0firehose0 /dev/mhi_0306_02.01.00_pipe_2 2>/dev/null || true
        set --
        for _pair in \
            21:sbl1.mbn 23:aop.mbn 25:tz.mbn 33:hyp.mbn \
            34:mdmddr.mbn 36:multi_image_qti.mbn 37:multi_image.mbn \
            38:xbl_cfg.elf 40:apdp.mbn 41:devcfg.mbn 42:sec.elf \
            6:apps.mbn 8:qdsp6sw.mbn 29:acdb.mbn \
            16:efs1.bin 17:efs2.bin 20:efs3.bin; do
            _file="${_pair#*:}"
            if [ -r "$KS_STAGE/$_file" ]; then
                set -- "$@" -s "$_pair"
            else
                echo "WARN: skipping missing Sahara image $_pair" >> "$KS_LOG"
            fi
        done

        timeout -s KILL 45 /vendor/bin/ks \
            -p /dev/wwan0firehose0 \
            -w "$KS_WORK/" \
            -b "$KS_STAGE/" \
            "$@" >> "$KS_LOG" 2>&1
        KS_RC=$?
        echo "ks_rc=$KS_RC" >> "$KS_LOG"
        if [ "$KS_RC" -eq 0 ]; then
            for _e in $(seq 1 20); do
                _st=$(cat /sys/bus/msm_subsys/devices/subsys0/state 2>/dev/null || echo "")
                if [ "$_st" = "ONLINE" ] && [ -c /dev/wwan0fastboot0 ]; then
                    break
                fi
                sleep 1
            done
            for _wdev in /dev/wwan0fastboot0 /dev/wwan0qcdm0 /dev/wwan0qmi0 /dev/wwan0at0; do
                [ -c "$_wdev" ] || continue
                chown radio:radio "$_wdev" 2>/dev/null || true
                chmod 0660 "$_wdev" 2>/dev/null || true
            done
            for _pdev in /sys/bus/pci/devices/0002:00:00.0 /sys/bus/pci/devices/0002:01:00.0; do
                [ -w "$_pdev/power/control" ] && echo on > "$_pdev/power/control" 2>/dev/null || true
            done
            [ -c /dev/wwan0fastboot0 ] && ln -sf /dev/wwan0fastboot0 /dev/mhi_0306_02.01.00_pipe_10 2>/dev/null || true
            [ -c /dev/wwan0qcdm0 ] && ln -sf /dev/wwan0qcdm0 /dev/mhi_0306_02.01.00_pipe_4 2>/dev/null || true
            [ -c /dev/wwan0qmi0 ] && ln -sf /dev/wwan0qmi0 /dev/mhi_0306_02.01.00_pipe_14 2>/dev/null || true
            [ -c /dev/wwan0at0 ] && ln -sf /dev/wwan0at0 /dev/mhi_0306_02.01.00_pipe_32 2>/dev/null || true

            for sdir in /sys/bus/esoc/devices/esoc* /sys/bus/msm_subsys/devices/subsys*; do
                [ -d "$sdir" ] || continue
                chmod 0444 "$sdir/esoc_name" "$sdir/esoc_link" "$sdir/esoc_link_info" "$sdir/name" "$sdir/state" 2>/dev/null || true
            done
            if [ -c /dev/esoc-0 ]; then
                chown system:radio /dev/esoc-0 2>/dev/null || true
                chmod 0660 /dev/esoc-0 2>/dev/null || true
            fi

            # Re-assert PCIe devices awake (D0/M0) and disable ASPM/L1SS after SDX55M enters Mission Mode
            # Prevents PCIe L1.1/L1.2 link-exit timeout -> MHI SYS_ERR -> subsys0=OFFLINE
            for _pdev in /sys/bus/pci/devices/*; do
                [ -w "$_pdev/power/control" ] && echo on > "$_pdev/power/control" 2>/dev/null || true
                for _aspm in l0s_aspm l1_aspm l1_1_aspm l1_2_aspm l1_1_pcipm l1_2_pcipm; do
                    [ -w "$_pdev/link/$_aspm" ] && echo 0 > "$_pdev/link/$_aspm" 2>/dev/null || true
                done
            done

            # Restart vendor radio/QMI/IMS daemons so libmdmdetect + qcrild + imsdatadaemon re-probe ONLINE SDX55M
            # (omit vendor.dataqti which requires /dev/ipa and crash-loops on mainline)
            for _svc in vendor.pd_mapper vendor.per_mgr vendor.tftp_server vendor.qmipriod \
                        vendor.netmgrd vendor.port-bridge \
                        vendor.qcrild vendor.qcrild2 vendor.ril-daemon \
                        vendor.imsqmidaemon vendor.imsdatadaemon vendor.ims_rtp_daemon \
                        gnss_service vendor.qti.gnss loc_launcher; do
                if [ -n "$(getprop "init.svc.$_svc" 2>/dev/null)" ]; then
                    setprop ctl.restart "$_svc" 2>/dev/null || true
                    echo "restarted $_svc" >> "$KS_LOG"
                fi
            done
            echo "subsys0_state=$(cat /sys/bus/msm_subsys/devices/subsys0/state 2>/dev/null || echo unknown)" >> "$KS_LOG"
        fi
        echo "SDX55M ks finished (rc=$KS_RC, subsys0=$(cat /sys/bus/msm_subsys/devices/subsys0/state 2>/dev/null || echo unknown))" >> "$LOG"
    else
        echo "SDX55M ks skipped (firehose=$( [ -c /dev/wwan0firehose0 ] && echo 1 || echo 0 ) ks=$( [ -x /vendor/bin/ks ] && echo 1 || echo 0 ) fw=$( [ -d "$FW_SDX55" ] && echo 1 || echo 0 ))" >> "$LOG"
    fi
) &

# Venus hardware video codec post-boot bind (enabled by default with crash-trip guard)
(
    _vtrip="/data/local/tmp/.venus_tripped"
    if [ -e /data/local/tmp/disable_venus ] || [ -e "$_vtrip" ]; then
        log_sync "[STEP] qcom-venus skipped (disable_venus or prior trip-guard set)"
        exit 0
    fi
    sleep 16
    if [ -r /vendor/firmware_mnt/image/venus.mdt ] && [ -d /sys/bus/platform/devices/aa00000.video-codec ] && [ ! -d /sys/bus/platform/drivers/qcom-venus/aa00000.video-codec ]; then
        log_sync "[STEP] binding qcom-venus (aa00000.video-codec)"
        mkdir -p /dev/alioth_fw 2>/dev/null || true
        for _vfw in /vendor/firmware_mnt/image/venus.mdt /vendor/firmware_mnt/image/venus.b*; do
            [ -r "$_vfw" ] || continue
            ln -sf "$_vfw" "/dev/alioth_fw/$(basename "$_vfw")" 2>/dev/null || true
        done
        [ -w /sys/module/firmware_class/parameters/path ] && \
            echo /dev/alioth_fw > /sys/module/firmware_class/parameters/path 2>/dev/null || true
        touch "$_vtrip" 2>/dev/null || true
        sync 2>/dev/null || true
        if echo aa00000.video-codec > /sys/bus/platform/drivers/qcom-venus/bind 2>>"$LOG"; then
            rm -f "$_vtrip" 2>/dev/null || true
            sync 2>/dev/null || true
            log_sync "[STEP] Rebound qcom-venus (aa00000.video-codec) post-boot"
            for _vdev in /dev/video*; do
                [ -c "$_vdev" ] || continue
                chmod 0666 "$_vdev" 2>/dev/null || true
                chcon u:object_r:video_device:s0 "$_vdev" 2>/dev/null || true
            done
            for _msvc in vendor.qti.media.c2@1.0-service vendor.media.omx media.codec; do
                if [ -n "$(getprop "init.svc.$_msvc" 2>/dev/null)" ]; then
                    setprop ctl.restart "$_msvc" 2>/dev/null || true
                    echo "restarted $_msvc after qcom-venus bind" >> "$LOG"
                fi
            done
        else
            rm -f "$_vtrip" 2>/dev/null || true
            sync 2>/dev/null || true
            echo "WARN: qcom-venus post-boot bind failed" >> "$LOG"
        fi
    fi
) &

# Spectra 480 CamX (camera.ko) + PM8150L flash post-boot bring-up with automatic trip-guard:
# If insmod ever triggers a hard SoC freeze, .camera_ko_tripped remains synced on disk so the
# next boot automatically skips camera.ko and boots cleanly without bootlooping.
(
    _ctrip="/data/local/tmp/.camera_ko_tripped"
    if [ -e /data/local/tmp/disable_camera_ko ] || [ -e "$_ctrip" ]; then
        for _csvc in vendor.camera-provider-2-4 vendor.camera-provider-2-7 vendor.camera-provider; do
            if [ -n "$(getprop "init.svc.$_csvc" 2>/dev/null)" ]; then
                setprop ctl.stop "$_csvc" 2>/dev/null || true
            fi
        done
        log_sync "[STEP] camera.ko skipped (disable_camera_ko or prior trip-guard set)"
        exit 0
    fi
    # Pause camera-provider during early settle so it never races with camera.ko insmod
    for _csvc in vendor.camera-provider-2-4 vendor.camera-provider-2-7 vendor.camera-provider; do
        if [ -n "$(getprop "init.svc.$_csvc" 2>/dev/null)" ]; then
            setprop ctl.stop "$_csvc" 2>/dev/null || true
        fi
    done
    sleep 22
    log_sync "[STEP] loading camera.ko post-boot (trip-guard armed)"
    if [ ! -r /dev/alioth_fw/CAMERA_ICP.elf ]; then
        mkdir -p /dev/alioth_fw 2>/dev/null || true
        for _icp in /vendor/firmware/CAMERA_ICP.elf /vendor/firmware_mnt/image/CAMERA_ICP.elf /vendor/firmware/CAMERA_ICP_170.elf; do
            if [ -r "$_icp" ]; then
                ln -sf "$_icp" /dev/alioth_fw/CAMERA_ICP.elf 2>/dev/null || true
                break
            fi
        done
        [ -w /sys/module/firmware_class/parameters/path ] && \
            echo /dev/alioth_fw > /sys/module/firmware_class/parameters/path 2>/dev/null || true
    fi
    if [ ! -d /sys/module/camera ]; then
        SCRIPT_DIR="${0%/*}"
        for cam_ko in "$SCRIPT_DIR/camera.ko" /data/adb/alioth_ack618_rt/camera.ko /alioth_payload/camera.ko /data/adb/modules/alioth_ack618/camera.ko; do
            if [ -r "$cam_ko" ]; then
                touch "$_ctrip" 2>/dev/null || true
                sync 2>/dev/null || true
                insmod "$cam_ko" 2>>"$LOG" && log_sync "[STEP] service.sh loaded $cam_ko"
                rm -f "$_ctrip" 2>/dev/null || true
                sync 2>/dev/null || true
                break
            fi
        done
    fi
    if [ -d /sys/module/camera ]; then
        for _vdev in /dev/video*; do
            [ -c "$_vdev" ] || continue
            chown system:camera "$_vdev" 2>/dev/null || true
            chmod 0666 "$_vdev" 2>/dev/null || true
            chcon u:object_r:video_device:s0 "$_vdev" 2>/dev/null || true
        done
        for _vdev in /dev/media* /dev/v4l-subdev*; do
            [ -c "$_vdev" ] || continue
            chown system:camera "$_vdev" 2>/dev/null || true
            chmod 0660 "$_vdev" 2>/dev/null || true
            chcon u:object_r:video_device:s0 "$_vdev" 2>/dev/null || true
        done
        for _csvc in vendor.camera-provider-2-4 vendor.camera-provider-2-7 vendor.camera-provider cameraserver; do
            if [ -n "$(getprop "init.svc.$_csvc" 2>/dev/null)" ]; then
                setprop ctl.restart "$_csvc" 2>/dev/null || true
                echo "restarted $_csvc post-boot after camera.ko" >> "$LOG"
            fi
        done
    fi
) &

# Re-assert panel0-backlight, PM8150L torch LED, and /dev/esoc-0 permissions/labels
# after sys.boot_completed (init/ueventd restorecon can revert early post-fs-data labels)
if [ -d /sys/class/backlight/panel0-backlight ]; then
    BL_DIR=$(readlink -f /sys/class/backlight/panel0-backlight 2>/dev/null || echo /sys/class/backlight/panel0-backlight)
    for bf in brightness max_brightness bl_power dc_enable dimming hbm_mode; do
        [ -e "$BL_DIR/$bf" ] || continue
        chown system:system "$BL_DIR/$bf" 2>/dev/null || true
        chmod 0664 "$BL_DIR/$bf" 2>/dev/null || true
        chcon u:object_r:vendor_sysfs_graphics:s0 "$BL_DIR/$bf" 2>/dev/null || true
    done
fi

for vdir in /sys/class/leds/vibrator /sys/bus/i2c/devices/*-005a; do
    [ -d "$vdir" ] || continue
    VREAL=$(readlink -f "$vdir" 2>/dev/null || echo "$vdir")
    for vf in activate duration gain vmax state index ram_vbat_comp activate_mode effect_id auto_boost seq loop rtp f0 f0_value f0_save osc_save custom_wave brightness; do
        [ -e "$VREAL/$vf" ] || continue
        chown system:system "$VREAL/$vf" 2>/dev/null || true
        chmod 0664 "$VREAL/$vf" 2>/dev/null || true
        chcon u:object_r:sysfs_leds:s0 "$VREAL/$vf" 2>/dev/null || true
    done
    [ -e "$VREAL/custom_wave" ] && chmod 0666 "$VREAL/custom_wave" 2>/dev/null || true
done
if [ -c /dev/aw8697_haptic ]; then
    chown system:system /dev/aw8697_haptic 2>/dev/null || true
    chmod 0666 /dev/aw8697_haptic 2>/dev/null || true
fi
for led in /sys/class/leds/*flash* /sys/class/leds/*torch*; do
    [ -d "$led" ] || continue
    LED_REAL=$(readlink -f "$led" 2>/dev/null || echo "$led")
    for f in brightness max_brightness trigger flash_strobe flash_timeout flash_brightness max_flash_brightness; do
        [ -e "$LED_REAL/$f" ] || continue
        chown system:camera "$LED_REAL/$f" 2>/dev/null || true
        chmod 0664 "$LED_REAL/$f" 2>/dev/null || true
        chcon u:object_r:sysfs_leds:s0 "$LED_REAL/$f" 2>/dev/null || true
    done
done
for vdev in /dev/video*; do
    [ -c "$vdev" ] || continue
    chown system:camera "$vdev" 2>/dev/null || true
    chmod 0666 "$vdev" 2>/dev/null || true
    chcon u:object_r:video_device:s0 "$vdev" 2>/dev/null || true
done
for vdev in /dev/media* /dev/v4l-subdev*; do
    [ -c "$vdev" ] || continue
    chown system:camera "$vdev" 2>/dev/null || true
    chmod 0660 "$vdev" 2>/dev/null || true
    chcon u:object_r:video_device:s0 "$vdev" 2>/dev/null || true
done
if [ -c /dev/esoc-0 ]; then
    chown system:radio /dev/esoc-0 2>/dev/null || true
    chmod 0660 /dev/esoc-0 2>/dev/null || true
fi
if [ -c /dev/lirc0 ]; then
    chown system:system /dev/lirc0 2>/dev/null || true
    chmod 0660 /dev/lirc0 2>/dev/null || true
fi
FPC_DIR=""
if [ -d /sys/devices/platform/soc/soc:fingerprint_fpc ]; then
    FPC_DIR=/sys/devices/platform/soc/soc:fingerprint_fpc
elif [ -d /sys/devices/platform/soc/soc:fpc1020 ]; then
    FPC_DIR=/sys/devices/platform/soc/soc:fpc1020
fi
if [ -n "$FPC_DIR" ]; then
    for f in irq_enable wakeup_enable hw_reset regulator_enable compatible_all device_prepare fingerdown_wait clk_enable request_vreg simulate_irq power_cfg; do
        [ -e "$FPC_DIR/$f" ] || continue
        chown system:system "$FPC_DIR/$f" 2>/dev/null || true
        chmod 0664 "$FPC_DIR/$f" 2>/dev/null || true
    done
    for f in irq finger_irq vendor; do
        [ -e "$FPC_DIR/$f" ] || continue
        chown system:system "$FPC_DIR/$f" 2>/dev/null || true
        chmod 0444 "$FPC_DIR/$f" 2>/dev/null || true
    done
fi

# Re-assert DWC3 runtime PM awake after boot_completed so ADB stays connected
keep_usb_awake

log_sync "=== alioth_ack618 runtime service.sh done ==="
