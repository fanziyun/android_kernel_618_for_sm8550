#!/system/bin/sh
# Run install and rollback as root in the same mount namespace as the provider.
set -eu
umask 077
snpe=/vendor/lib64/libSNPE.so
qnn=/vendor/lib64/libQnnHtp.so
snpe_candidate=/data/local/tmp/libSNPE-resume-candidate.so
qnn_candidate=/data/local/tmp/libQnnHtp-exception-candidate.so
original_snpe=88f8781476d7f2ad2d851162529859114e55c53ae8a7f5eb2c5c4063dac416c6
original_qnn=c6c96cce5d7207aab44c5242f9c395175ba611d4d505ea717391c3d6585df130
expected_snpe=854c3aa75e9128d04798ca07f64e4b490ae332e9a45294a6d47e7a866a320647
expected_qnn=64113c259aceff29d54c7e12f400022d1d4ff1235bf9614f39093dafbcbc5a02
service=vendor.camera-provider
action=${1:-check}
case "$action" in
  check) exec sha256sum "$snpe" "$qnn" ;;
  install|rollback) ;;
  *) echo 'usage: check | install | rollback' >&2; exit 2 ;;
esac

verify() {
  actual=$(sha256sum "$1") || return 1
  [ "${actual%% *}" = "$2" ] || { echo "$1 SHA-256 mismatch" >&2; return 1; }
}

# Mount IDs can be reused. Include the source and per-mount options as well.
# Android's stock shell has grep but may lack awk. A stacked bind is ambiguous.
mount_record() {
  rows=$(grep -F " $1 " /proc/self/mountinfo) || [ "$?" = 1 ] || return 1
  record=
  while read -r mid parent device source target options rest; do
    [ "$target" = "$1" ] || continue
    [ -z "$record" ] || return 1
    record="$options $mid $parent $device $source"
  done <<EOF
$rows
EOF
  printf '%s\n' "$record"
}

wait_service() {
  tries=0
  until [ "$(getprop init.svc.$service)" = "$1" ]; do
    tries=$((tries + 1))
    [ "$tries" -lt 50 ] || { echo "$service did not reach $1" >&2; return 1; }
    sleep 0.1
  done
}

start_service() {
  setprop ctl.start "$service" && wait_service running
}

stop_service() {
  setprop ctl.stop "$service" && wait_service stopped
}

bind_library() {
  record=$(mount_record "$1") || return 1
  [ -z "$record" ] || return 1
  mount --bind "$state/$2" "$1"
  mount -o remount,bind,ro,nodev,nosuid "$state/$2" "$1"
  record=$(mount_record "$1")
  case "$record" in 'ro '*|ro,*) ;; *) return 1 ;; esac
  [ "$state/$2" -ef "$1" ]
  printf '%s\n' "$record" > "$state/$2.id"
  verify "$1" "$3"
}

# The private copy identifies a bind interrupted before recording the remount.
# Later rollbacks also require the saved mount record, even for identical bytes.
owned_or_absent() {
  record=$(mount_record "$1") || return 1
  if [ -z "$record" ]; then
    [ ! -e "$state/$2.id" ] || return 1
    return 0
  fi
  [ "$installing" = 1 ] || [ -s "$state/$2.id" ] || return 1
  [ ! -s "$state/$2.id" ] || [ "$record" = "$(cat "$state/$2.id")" ] || return 1
  [ "$state/$2" -ef "$1" ]
}

restore_library() {
  owned_or_absent "$1" "$2" || { echo "Unknown mount at $1" >&2; return 1; }
  if [ -n "$record" ]; then
    umount "$1" || return 1
    rm -f "$state/$2.id" || return 1
  fi
  verify "$1" "$3" || return 1
  rm -f "$state/$2"
}

restore_both() {
  failed=0
  restore_library "$qnn" qnn "$original_qnn" || failed=1
  restore_library "$snpe" snpe "$original_snpe" || failed=1
  [ "$failed" = 0 ] && rmdir "$state"
}

finish() {
  rc=$?
  trap - EXIT
  trap '' HUP INT TERM
  set +e
  if [ "$installing" = 1 ]; then
    restore_both || rc=1
  fi
  if [ "$restart" = 1 ]; then
    start_service || rc=1
  fi
  rmdir "$state.lock" || rc=1
  exit "$rc"
}

# State belongs to this boot. Keep it outside shell-writable /data/local/tmp.
boot=$(cat /proc/sys/kernel/random/boot_id)
state=/data/local/k618-qnn-$boot
installing=0
restart=0
mkdir "$state.lock"
trap finish EXIT
trap 'exit 1' HUP INT TERM

if [ "$action" = install ]; then
  for target in "$snpe" "$qnn"; do
    record=$(mount_record "$target")
    [ -z "$record" ] || { echo "Existing mount at $target" >&2; exit 1; }
  done
  verify "$snpe" "$original_snpe"
  verify "$qnn" "$original_qnn"
  mkdir "$state"
  installing=1
  cp "$snpe_candidate" "$state/snpe"
  cp "$qnn_candidate" "$state/qnn"
  verify "$state/snpe" "$expected_snpe"
  verify "$state/qnn" "$expected_qnn"
  chmod 644 "$state/snpe" "$state/qnn"
  chcon u:object_r:vendor_file:s0 "$state/snpe" "$state/qnn"
else
  [ -d "$state" ] || { echo 'No installation recorded for this boot' >&2; exit 1; }
  if ! owned_or_absent "$qnn" qnn || ! owned_or_absent "$snpe" snpe; then
    echo 'Mount changed or wrong namespace; refusing rollback' >&2
    exit 1
  fi
fi

case "$action:$(getprop init.svc.$service)" in
  *:running|rollback:restarting)
    am force-stop com.android.camera
    restart=1
    stop_service ;;
  *:stopped) ;;
  *) echo "Unknown or unstable $service state" >&2; exit 1 ;;
esac
if [ "$action" = install ]; then
  bind_library "$snpe" snpe "$expected_snpe"
  bind_library "$qnn" qnn "$expected_qnn"
fi
# Finish both unmounts or commit both binds before handling a service restart.
trap '' HUP INT TERM
if [ "$action" = rollback ]; then
  restore_both
fi
if [ "$restart" = 1 ]; then
  if ! start_service; then
    # init may have accepted the start even if the provider never became ready.
    # Stop it before EXIT restores the originals and retries the start.
    stop_service || echo 'Unable to confirm provider stop' >&2
    exit 1
  fi
  restart=0
fi
installing=0
sha256sum "$snpe" "$qnn"
