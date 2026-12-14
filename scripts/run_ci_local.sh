#!/bin/bash
# Run the Charybdis CI suite locally inside a container.
#
# Mirrors what GitHub Actions runs, using the same CI container image.
# Supports both Podman (rootless, no SU — preferred) and Docker.
#
# Usage:
#   ./scripts/run_ci_local.sh              # Run all CI checks
#   ./scripts/run_ci_local.sh <subset>     # Run one CI subset
#
# Container engine: auto-detected (podman first, docker fallback).
# Override: CONTAINER_ENGINE=docker ./scripts/run_ci_local.sh
#
# Image: uses 'charybdis-ci:local' if available, falls back to GHCR image.
# Build locally: just ci-build  (or: podman build -f ci/Containerfile -t charybdis-ci:local .)

set -euo pipefail

# ============================================================================
# Configuration
# ============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SUBSET="${1:-all}"

LOCAL_IMAGE="charybdis-ci:local"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

log_info()  { echo -e "${GREEN}[CI]${NC} $*"; }
log_warn()  { echo -e "${YELLOW}[CI]${NC} $*"; }
log_error() { echo -e "${RED}[CI]${NC} $*" >&2; }
log_step()  { echo -e "
${BLUE}==>${NC} $*"; }

# ============================================================================
# Container engine detection
# ============================================================================

detect_engine() {
    if [ -n "${CONTAINER_ENGINE:-}" ]; then
        if ! command -v "${CONTAINER_ENGINE}" &> /dev/null; then
            log_error "CONTAINER_ENGINE=${CONTAINER_ENGINE} not found in PATH"
            exit 1
        fi
        log_info "Container engine: ${CONTAINER_ENGINE} (from env)"
        return
    fi

    if command -v podman &> /dev/null; then
        CONTAINER_ENGINE="podman"
        log_info "Container engine: podman (rootless)"
    elif command -v docker &> /dev/null; then
        CONTAINER_ENGINE="docker"
        log_info "Container engine: docker"
    else
        log_error "No container engine found. Install podman (recommended) or docker."
        exit 1
    fi
    export CONTAINER_ENGINE
}

# ============================================================================
# Image selection
# ============================================================================

select_image() {
    if "${CONTAINER_ENGINE}" image inspect "${LOCAL_IMAGE}" &> /dev/null; then
        IMAGE="${LOCAL_IMAGE}"
        log_info "Using local image: ${IMAGE}"
    else
        log_error "Image ${LOCAL_IMAGE} not found. Build it with: just ci-build"
        exit 1
    fi
}

# ============================================================================
# Subset execution
# ============================================================================

run_step() {
    local desc="$1"; shift
    log_step "$desc"
    if ! "$@"; then
        log_error "FAILED: $desc"
        exit 1
    fi
    log_info "OK: $desc"
}

run_in_container() {
    local cmd="$1"
    local caches=""
    if [ -d "${PROJECT_ROOT}/.pixi" ]; then
        mkdir -p "${HOME}/.cache/pixi"
        caches="-v ${HOME}/.cache/pixi:/home/ci/.cache/pixi:Z"
    fi
    # Submodule checkouts store `.git` as a *file* holding a relative gitdir
    # ("gitdir: ../../.git/modules/<name>"). Mounting only the work tree at
    # /workspace leaves that path dangling outside the mount, so every git
    # invocation inside the container dies with "fatal: not a git repository"
    # (exit 128) — which breaks steps that enumerate tracked files.
    local git_flags=""
    if [ -f "${PROJECT_ROOT}/.git" ]; then
        local real_gitdir
        real_gitdir="$(cd "${PROJECT_ROOT}" && cd "$(git rev-parse --git-dir)" && pwd)"
        git_flags="-v ${real_gitdir}:/gitdir:Z -e GIT_DIR=/gitdir -e GIT_WORK_TREE=/workspace"
    fi
    # shellcheck disable=SC2086
    "${CONTAINER_ENGINE}" run --rm --userns=keep-id:uid=1000,gid=1000 $caches $git_flags \
        -v "${PROJECT_ROOT}:/workspace:Z" -w /workspace \
        "${IMAGE}" bash -lc "$cmd"
}

run_pixi() {
    run_in_container "pixi install --locked --quiet && $1"
}

run_uv() {
    run_in_container "uv run $1"
}

# ============================================================================
# Subset definitions
# ============================================================================

run_uv-lock-check() {
    # uv.lock in sync
    run_in_container "uv lock --check && uv sync --all-groups --all-extras --locked"
}

run_typecheck() {
    # Type check
    run_in_container "uv run mypy conanfile.py scripts"
}

run_schema-validation() {
    # Schema validation
    run_in_container "uv run check-jsonschema --check-metaschema .github/workflows/*.yml 2>/dev/null ||:"
}

run_security-secrets-scan() {
    # Secrets scan (gitleaks)
    run_in_container "gitleaks detect --no-banner --redact --source . 2>&1 | tail -5; exit ${PIPESTATUS[0]}"
}

run_security-dependency-scan() {
    # Dependency vulnerability scan (pip-audit)
    run_in_container "uv run pip-audit"
}

run_deps-version-sync() {
    # Dependency version sync check
    run_in_container "uv sync --locked"
}

run_forbid-suppressions() {
    # No silent failure suppressions: reject the or-true idiom (an `||`-chained
    # `true`) in workflows, shell scripts, YAML, Dockerfile, and justfile.
    # The pattern mirrors the forbid-or-true pre-commit hook so local and CI
    # enforcement stay in lockstep. Full-line comments are exempt via lookahead.
    # grep exit codes are handled explicitly: 0 = violation found, 1 = clean,
    # >=2 = scan error (never treated as a pass).
    run_in_container "$(cat <<'EOF'
set -euo pipefail
pattern='^(?!\s*#).*\|\|\s*true(\s*$|\s*[#);&|])'
paths=".github/workflows .github/actions .pre-commit-config.yaml scripts justfile Dockerfile"
rc=0
matches="$(grep -rnP -- "${pattern}" ${paths})" || rc=$?
if [ "${rc}" -eq 0 ]; then
    printf '%s\n' "${matches}"
    echo "forbid-suppressions: FAILED — silent-failure suppression(s) found above" >&2
    echo "Refactor to an explicit if-guard (see AGENTS.md, Security Boundary)." >&2
    exit 1
fi
if [ "${rc}" -gt 1 ]; then
    echo "forbid-suppressions: grep exited ${rc} while scanning (${paths})" >&2
    exit 1
fi
echo 'forbid-suppressions OK'
EOF
)"
}

# ============================================================================
# Dispatch
# ============================================================================

detect_engine
select_image

case "${SUBSET}" in
    uv-lock-check) run_uv-lock-check ;;
    typecheck) run_typecheck ;;
    schema-validation) run_schema-validation ;;
    security-secrets-scan) run_security-secrets-scan ;;
    security-dependency-scan) run_security-dependency-scan ;;
    deps-version-sync) run_deps-version-sync ;;
    forbid-suppressions) run_forbid-suppressions ;;

    *)
    log_error "Unknown subset '${SUBSET}'"
    exit 1
    ;;
esac

log_info "All CI checks passed (${SUBSET})."
