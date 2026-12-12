#!/usr/bin/env bash
# Validates a Conventional Commits header in plain bash (zero external dependencies).
# Extending: add to SCOPES whenever a new top-level module appears.
set -euo pipefail

TYPES=(feat fix refactor perf test docs build ci chore style revert)
SCOPES=(
  bridge conversation notification voice hardware router core # C++ runtime modules
  speech scripts                                              # Mac speech server & helpers
  ci build deps docs                                          # infrastructure & docs
)

readonly MAX_LENGTH=72

title="${1-}"
errors=()
join() { local IFS='|'; echo "$*"; }

if [[ -z "$title" ]]; then
  echo "::error::The commit title is empty."
  exit 1
fi

if [[ ! "$title" =~ ^([a-zA-Z]+)(\(([^\)]*)\))?(!)?:[[:space:]](.+)$ ]]; then
  cat <<EOF
::error::Not a Conventional Commits header: "$title"

Expected:  type(scope): subject
Examples:  feat(bridge): parse Slack Socket Mode message_changed deltas
           fix(hardware): debounce aw9610x double-tap window
           test(conversation): cover multi-message thread tracking
EOF
  exit 1
fi

type="${BASH_REMATCH[1]}"
scope="${BASH_REMATCH[3]}"
has_scope="${BASH_REMATCH[2]}"
subject="${BASH_REMATCH[5]}"

if [[ ! " ${TYPES[*]} " == *" $type "* ]]; then
  errors+=("unknown type '$type': use one of $(join "${TYPES[@]}")")
fi

if [[ -n "$has_scope" ]]; then
  if [[ -z "$scope" ]]; then
    errors+=("empty scope '()': drop the parentheses when the change has no single scope")
  elif [[ ! " ${SCOPES[*]} " == *" $scope "* ]]; then
    errors+=("unknown scope '$scope': use one of $(join "${SCOPES[@]}"), or drop the scope entirely")
    errors+=("  if this is a genuinely new module, add it to SCOPES in $(basename "$0")")
  fi
fi

if [[ "$subject" =~ ^[A-Z] ]]; then
  errors+=("the subject starts with a capital: '${subject}'")
fi

if [[ "$subject" == *. ]]; then
  errors+=("the subject ends with a period")
fi

if (( ${#title} > MAX_LENGTH )); then
  errors+=("the title is ${#title} characters, over the $MAX_LENGTH limit")
fi

if (( ${#errors[@]} > 0 )); then
  {
    echo "::error::\"$title\" does not follow the convention:"
    printf '  - %s\n' "${errors[@]}"
  } >&2
  exit 1
fi

echo "OK: $title"
