#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# While playback is stuck (before seeking, leaving the app or restarting):
# adb shell sh -s [package] < verification/collect-marble-video.sh > marble-video.txt
# Read only. Never print layer names, process IDs, media paths or raw logs.

pkg=${1:-com.ss.android.ugc.aweme}
printf 'kernel: '; uname -r
printf 'codec variant: '; getprop ro.media.xml_variant.codecs
for mod in msm_video msm_drm; do
    printf '%s: ' "$mod"; cat "/sys/module/$mod/initstate" 2>/dev/null || echo unavailable
done

# Use the same layer names for both samples. TextureView may have no separate
# video layer; a moving app surface alone does not prove video is advancing.
layers=$(dumpsys -t 3 SurfaceFlinger --list 2>/dev/null | awk -v pkg="$pkg" '
    index($0, pkg) && /SurfaceView|BLAST/ { print; if (++n == 4) exit }')
for sample in 1 2; do
    [ "$sample" = 1 ] || sleep 2
    printf 'sample %s, uptime: ' "$sample"; cut -d' ' -f1 /proc/uptime
    dumpsys -t 3 media.resource_manager 2>/dev/null | awk '
        /Events logs/ { exit }
        /^[[:space:]]*Name:/ {
            decoder = ""
            if (match(tolower($2), /^(c2|omx)\.(qti|qcom|android|google)\.(avc|hevc|vp9|vp8|av1|mpeg4)\.decoder([.](secure|low_latency))*/)) {
                decoder = substr($2, RSTART, RLENGTH)
                print "active decoder (system-wide):", decoder
                n++
            }
        }
        decoder && /^[[:space:]]*Config: [0-9]+ x [0-9]+,/ { print "size:", $2, $3, int($4); decoder = "" }
        END { if (!n) print "no matching decoder reported or service unavailable" }'
    if [ -z "$layers" ]; then echo 'no matching SurfaceFlinger layer'; continue; fi
    idx=0
    printf '%s\n' "$layers" | while IFS= read -r layer; do
        idx=$((idx + 1))
        case "$layer" in *SurfaceView*) kind=SurfaceView ;; *) kind=app ;; esac
        printf 'layer %d (%s) last present ns: ' "$idx" "$kind"
        dumpsys -t 2 SurfaceFlinger --latency "$layer" </dev/null 2>/dev/null | awk '
            NF == 3 && $2 ~ /^[0-9]+$/ && $2 > 0 && $2 != "9223372036854775807" { last = $2 }
            END { print last ? last : "unavailable" }'
    done
done

# Marker timestamps and frame counts only. Missing permissions or disabled
# driver statistics must not be interpreted as an idle decoder.
echo 'kernel markers (system-wide, seconds since boot):'
timeout 5 dmesg 2>&1 | awk '
    /Permission denied|Operation not permitted/ { denied = 1; next }
    /msm_vidc|sde_encoder|sde_plane|msm_drm/ {
        if (!match($0, /session error received|received session error|state changed to ERROR|session (close|stop) timed out|core init timed out|batch qbufs failed|failed vb2-qbuf|dqbuf cache ops failed|Offload response work failed|FW needs (input|output) buffers|irq [0-9]+ timeout|[0-9]+ms timeout on|faulting address|stats: counts \(etb,ebd,ftb,fbd\): [0-9]+ [0-9]+ [0-9]+ [0-9]+/)) next
        marker = substr($0, RSTART, RLENGTH)
        t = "?"; if (match($0, /^\[ *[0-9]+\.[0-9]+\]/)) t = substr($0, RSTART, RLENGTH)
        print t, marker; n++
    }
    END { if (!n) print denied ? "dmesg unavailable" : "no matching markers or unavailable" }' | tail -40

echo 'framework markers (system-wide, monotonic seconds):'
timeout 5 logcat -b main -b system -d -t 3000 -v threadtime -v monotonic 2>/dev/null | awk '
    $1 ~ /^[0-9]+\.[0-9]+$/ && $5 ~ /^(MediaCodec|CCodec|CCodecBufferChannel|Codec2Client|SurfaceFlinger|BufferQueueProducer|BufferQueueConsumer):?$/ {
        if (!match(tolower($0), /timed out|timeout|dead_object|signalerror|codec error|bufferqueue has been abandoned|dequeuebuffer failed|queuebuffer failed|fence wait failed/)) next
        print $1, $5, substr($0, RSTART, RLENGTH); n++
    }
    END { if (!n) print "no matching markers or unavailable" }' | tail -40
