# Ensure Debian PATH, sanitized TMPDIR (avoiding Android /data/local/tmp), and ~/.local/bin.
case ":${PATH:-}:" in
    *:/usr/bin:*) ;;
    *) PATH="/usr/local/bin:/usr/bin:/bin${PATH:+:$PATH}" ;;
esac

case "${TMPDIR:-}" in
    ""|/data/*) TMPDIR="/tmp" ;;
    *)
        if [ ! -d "$TMPDIR" ]; then
            TMPDIR="/tmp"
        fi
        ;;
esac
export TMPDIR

if [ -n "${HOME:-}" ] && [ -d "${HOME}/.local/bin" ]; then
    case ":${PATH:-}:" in
        *:"${HOME}/.local/bin":*) ;;
        *) PATH="${HOME}/.local/bin:${PATH}" ;;
    esac
fi
export PATH
