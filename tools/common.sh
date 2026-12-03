# Shared settings for the hta-re scripts. Paths are relative to the repository; put personal
# overrides (e.g. PROTONPATH=/path/to/your/proton) into local.env in the repository root.
HTA_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ -f "$HTA_REPO/local.env" ] && . "$HTA_REPO/local.env"
export HTA_GAME_DIR="${HTA_GAME_DIR:-$HTA_REPO/game}"
export WINEPREFIX="${WINEPREFIX:-$HTA_REPO/prefix}"
export GAMEID="${GAMEID:-umu-285500}"
export PROTONPATH="${PROTONPATH:-GE-Proton}"   # umu downloads the latest GE-Proton if needed
HTA_PY="python3"
[ -x "$HTA_REPO/.venv/bin/python" ] && HTA_PY="$HTA_REPO/.venv/bin/python"
