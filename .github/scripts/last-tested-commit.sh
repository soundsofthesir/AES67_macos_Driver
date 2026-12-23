#!/usr/bin/env bash
#
# last-tested-commit.sh
# Prints the newest commit whose CI run on main passed its tests, or nothing.
# ci.yml compares a push to main with it. A push that changes only text since
# then may report the tests as passed without running them.
#
#   GITHUB_REPOSITORY=owner/name last-tested-commit.sh     (needs gh and jq)
#
# It looks at the checks that such a push skips, not at the run's conclusion:
# coverage, Lint or clang-tidy can fail for a reason of their own, and would
# then make every push a full run until someone repairs them.

set -euo pipefail

runs="repos/$GITHUB_REPOSITORY/actions"

# Most runs on main are cancelled while they wait. Of the others, 20 is enough:
# when none of them passed, everything should run.
finished="$(gh api "$runs/workflows/ci.yml/runs?branch=main&event=push&status=completed&per_page=100" |
    jq -r '[.workflow_runs[] | select(.conclusion == "success" or .conclusion == "failure")][:20][] | "\(.id) \(.head_sha)"')"

while read -r id commit; do
    [ -n "$id" ] || continue
    # Keep these names in step with the jobs in ci.yml: a name that no run has
    # makes every push a full run. A text-only run reports the macOS and Linux
    # checks as passed too, and skips the servo job.
    passed="$(gh api "$runs/runs/$id/jobs?per_page=100" | jq '
        [.jobs[] | {name, conclusion}] as $jobs
        | def all_are($name; $allowed):
            [$jobs[] | select(.name == $name).conclusion] | length > 0 and all(IN($allowed[]));
          all("macOS (release)", "macOS (sanitizers)", "macOS (thread-sanitizer)",
              "Linux portable tests (g++)", "Linux portable tests (clang++)"; all_are(.; ["success"]))
          and all_are("PTP servo scenarios"; ["success", "skipped"])')"
    if [ "$passed" = true ]; then
        echo "$commit"
        exit 0
    fi
done <<< "$finished"
