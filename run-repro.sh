#!/usr/bin/env bash
#
# run-repro.sh — end-to-end harness for the smolvm tsi_stream_setsockopt
#                NULL-deref reproducer.
#
# What it does:
#   1. Creates a fresh Ubuntu smolvm VM (destroyed + recreated on every run
#      so artefacts from a previous panicked VM can't interfere).
#   2. Starts the VM, installs gcc + make, copies repro.c + Makefile, builds.
#   3. Runs ./repro inside the VM.
#   4. After the run (or after a timeout), dumps the agent-console serial log
#      and greps for the kernel oops + VERDICT line.
#   5. Exits 0 if the binary returned a FIXED verdict, 1 if the kernel crashed
#      (or if any step failed unexpectedly).
#
# Usage:
#   ./run-repro.sh [basic|accept|all]
#
#   Default mode: all
#
# Requirements:
#   smolvm CLI on $PATH, ssh-keygen, standard POSIX tools.
#
# Environment overrides:
#   SMOLVM_MACHINE_NAME  — VM name (default: smol-repro-$$)
#   SMOLVM_TIMEOUT       — seconds to wait for ./repro to finish (default: 30)
#   KEEP_VM              — set to 1 to leave the VM alive after the run

set -euo pipefail

# ---------------------------------------------------------------------------
# Config
# ---------------------------------------------------------------------------

REPRO_MODE="${1:-all}"
VM_NAME="${SMOLVM_MACHINE_NAME:-smol-repro-$$}"
TIMEOUT="${SMOLVM_TIMEOUT:-30}"
KEEP_VM="${KEEP_VM:-0}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

log() { printf '\033[1;34m[run-repro]\033[0m %s\n' "$*" >&2; }
die() { printf '\033[1;31m[run-repro] ERROR:\033[0m %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------------------
# Cleanup
# ---------------------------------------------------------------------------

cleanup() {
  local exit_code=$?
  if [[ "${KEEP_VM}" != "1" ]]; then
    log "cleaning up VM '${VM_NAME}'"
    smolvm machine stop  --name "${VM_NAME}" 2>/dev/null || true
    smolvm machine delete --name "${VM_NAME}" 2>/dev/null || true
  else
    log "KEEP_VM=1 — leaving VM '${VM_NAME}' alive"
  fi
  exit "${exit_code}"
}
trap cleanup EXIT

# ---------------------------------------------------------------------------
# Step 1: Create + start VM
# ---------------------------------------------------------------------------

log "creating VM '${VM_NAME}'"
smolvm machine stop  --name "${VM_NAME}" 2>/dev/null || true
smolvm machine delete --name "${VM_NAME}" 2>/dev/null || true
smolvm machine create "${VM_NAME}" --image ubuntu --net

log "starting VM '${VM_NAME}'"
smolvm machine start --name "${VM_NAME}"

# ---------------------------------------------------------------------------
# Step 2: Install build tools
# ---------------------------------------------------------------------------

log "installing gcc + make inside VM"
smolvm machine exec --name "${VM_NAME}" -- \
  bash -c 'DEBIAN_FRONTEND=noninteractive apt-get update -y -q && apt-get install -y -q --no-install-recommends gcc make libc6-dev 2>&1'

# ---------------------------------------------------------------------------
# Step 3: Copy sources and build
# ---------------------------------------------------------------------------

log "copying repro.c + Makefile"
smolvm machine cp "${SCRIPT_DIR}/repro.c"  "${VM_NAME}:/root/repro.c"
smolvm machine cp "${SCRIPT_DIR}/Makefile" "${VM_NAME}:/root/Makefile"

log "building repro"
smolvm machine exec --name "${VM_NAME}" -- \
  bash -c 'cd /root && make repro 2>&1'

# ---------------------------------------------------------------------------
# Step 4: Run the reproducer
# ---------------------------------------------------------------------------

REPRO_LOG="/tmp/repro-output-$$.txt"
log "running ./repro mode=${REPRO_MODE} (timeout ${TIMEOUT}s)"
log "===== BEGIN REPRO OUTPUT ====="

# Stream repro output live AND save it to a file.
# If the kernel panics, smolvm machine exec will eventually error out;
# `timeout` ensures we don't hang beyond TIMEOUT seconds.
REPRO_RC=0
timeout "${TIMEOUT}" \
  smolvm machine exec --name "${VM_NAME}" -- \
    bash -c "cd /root && ./repro '${REPRO_MODE}' 2>&1" \
  2>&1 | tee "${REPRO_LOG}" || REPRO_RC=$?

log "===== END REPRO OUTPUT ====="
REPRO_OUTPUT="$(cat "${REPRO_LOG}" 2>/dev/null || true)"

# ---------------------------------------------------------------------------
# Step 5: Dump the agent-console serial log
# ---------------------------------------------------------------------------

DATA_DIR="$(smolvm machine data-dir "${VM_NAME}" 2>/dev/null || echo '')"
CONSOLE_LOG=""
LOG_TRUNCATED=0
if [[ -n "${DATA_DIR}" && -f "${DATA_DIR}/agent-console.log" ]]; then
  CONSOLE_LOG="${DATA_DIR}/agent-console.log"
  log "agent log: ${CONSOLE_LOG}"
  # The smolvm agent-console.log contains JSON-structured agent logs, NOT the
  # guest kernel's UART output. Kernel oops/panics do not appear here.
  # However, an abruptly truncated log (last entry is "running container" with
  # no subsequent "container finished") is a reliable signal that the VM was
  # killed mid-execution — i.e., the kernel panicked.
  LAST_MSG="$(grep -o '"message":"[^"]*"' "${CONSOLE_LOG}" 2>/dev/null | tail -1 || true)"
  log "last agent log message: ${LAST_MSG}"
  if echo "${LAST_MSG}" | grep -q 'running container'; then
    LOG_TRUNCATED=1
    log "⚠  agent log truncated at 'running container' — VM was killed during repro run"
  fi
else
  log "agent log not found (DATA_DIR='${DATA_DIR}')"
fi

# ---------------------------------------------------------------------------
# Step 6: Verdict
# ---------------------------------------------------------------------------

log ""
log "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"

# Check agent log for kernel oops signature or truncation (VM killed mid-run).
# Note: the smolvm agent-console.log contains structured JSON from the smolvm
# agent process — NOT the guest kernel UART output. Kernel oops text will not
# appear here. Instead we use LOG_TRUNCATED (set above) as a corroborating
# signal alongside the missing VERDICT line.
OOPS_FOUND=0
if [[ "${LOG_TRUNCATED}" -eq 1 ]]; then
  OOPS_FOUND=1
fi

# Check repro output for VERDICT line
VERDICT_FIXED=0
if echo "${REPRO_OUTPUT}" | grep -q "VERDICT: bug appears FIXED"; then
  VERDICT_FIXED=1
fi

if [[ "${VERDICT_FIXED}" -eq 1 ]]; then
  log "✅  VERDICT: BUG FIXED — all setsockopt calls returned to userspace"
  log "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
  exit 0
elif [[ "${OOPS_FOUND}" -eq 1 ]]; then
  log "❌  VERDICT: BUG PRESENT — agent log truncated mid-run (VM killed by kernel panic)"
  log "   The smolvm agent stopped logging at 'running container' with no"
  log "   'container finished' entry — the guest kernel crashed under ./repro."
  log "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
  exit 1
elif [[ "${REPRO_RC}" -ne 0 ]] || echo "${REPRO_OUTPUT}" | grep -qi "unreachable\|exec.*failed\|connection refused"; then
  log "❌  VERDICT: BUG PRESENT — VM became unreachable (kernel panic took the VM down)"
  log "   The repro never printed DONE/VERDICT — the guest kernel crashed."
  if [[ -n "${CONSOLE_LOG}" ]]; then
    log "   Serial log: ${CONSOLE_LOG}"
  fi
  log "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
  exit 1
else
  log "⚠️   VERDICT: INCONCLUSIVE — repro exited (rc=${REPRO_RC}) but no FIXED verdict seen"
  log "   Check the output above. Possibly the VM is still alive but repro crashed"
  log "   for an unrelated reason, or the timeout fired before the binary finished."
  log "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
  exit 1
fi
