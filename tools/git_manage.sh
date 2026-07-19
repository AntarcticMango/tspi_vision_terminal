#!/usr/bin/env bash

# Git repository helper for this project.
# It never deletes local build products. "cleanup" only removes ignored files
# from Git's index so that .gitignore can take effect.

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
cd "$REPO_DIR"

if ! git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "error: $REPO_DIR is not a Git repository" >&2
    exit 1
fi

usage()
{
    cat <<'EOF'
Usage: tools/git_manage.sh <command>

Commands:
  status   Show repository status and tracked build products (default)
  check    Fail if ignored build products are still tracked
  cleanup  Remove ignored files from Git index, preserving local files
  staged   Show the exact changes currently staged for the next commit

Typical first use:
  tools/git_manage.sh cleanup
  tools/git_manage.sh staged
  git commit -m "chore: stop tracking build artifacts"
EOF
}

tracked_ignored()
{
    # --cached checks tracked paths only; ignored paths are emitted as NUL data
    # so unusual filenames remain safe.
    git ls-files -ci --exclude-standard -z
}

show_tracked_ignored()
{
    found=0
    while IFS= read -r -d '' path; do
        found=1
        printf '  %s\n' "$path"
    done < <(tracked_ignored)
    [ "$found" -eq 1 ]
}

command=${1:-status}
case "$command" in
    status)
        git status --short
        echo
        echo "Tracked files now covered by .gitignore:"
        if ! show_tracked_ignored; then
            echo "  (none)"
        fi
        ;;
    check)
        temporary_list=$(mktemp)
        trap 'rm -f "$temporary_list"' EXIT HUP INT TERM
        tracked_ignored | tr '\0' '\n' >"$temporary_list"
        if [ -s "$temporary_list" ]; then
            echo "error: ignored build products are still tracked:" >&2
            sed 's/^/  /' "$temporary_list" >&2
            echo "run: tools/git_manage.sh cleanup" >&2
            exit 1
        fi
        echo "OK: no ignored build products are tracked"
        ;;
    cleanup)
        temporary_list=$(mktemp)
        trap 'rm -f "$temporary_list"' EXIT HUP INT TERM
        tracked_ignored >"$temporary_list"
        if [ ! -s "$temporary_list" ]; then
            echo "Nothing to clean: ignored build products are not tracked."
            exit 0
        fi
        echo "Removing ignored files from Git index (local files are kept):"
        while IFS= read -r -d '' path; do
            printf '  %s\n' "$path"
            git rm --cached --quiet -- "$path"
        done <"$temporary_list"
        echo
        echo "Done. Review with: tools/git_manage.sh staged"
        ;;
    staged)
        git status --short
        echo
        git diff --cached --stat
        ;;
    -h|--help|help)
        usage
        ;;
    *)
        echo "error: unknown command: $command" >&2
        usage >&2
        exit 2
        ;;
esac
