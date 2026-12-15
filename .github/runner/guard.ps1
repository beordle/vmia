# Install outside the checkout. Only the native Windows jobs use this runner.
$ErrorActionPreference = 'Stop'
$payload = Get-Content -LiteralPath $env:GITHUB_EVENT_PATH -Raw -Encoding UTF8 | ConvertFrom-Json
$ref = $env:GITHUB_REF
# A scheduled run's payload may hold no repository: then the runner's own word for it.
$repoId = $null
if ($payload.PSObject.Properties['repository']) {
    $repoId = $payload.repository.id
} elseif ($env:GITHUB_EVENT_NAME -ceq 'schedule') {
    $repoId = $env:GITHUB_REPOSITORY_ID
}
if ([string]$repoId -cne '1494010421' -or $env:GITHUB_REPOSITORY -cne 'beordle/vmia' -or
    $env:GITHUB_ACTOR_ID -cne '2276098' -or $env:GITHUB_TRIGGERING_ACTOR -cne 'beordle') {
    throw 'VMIA runner rejected repository or operator'
}
$push = $env:GITHUB_EVENT_NAME -ceq 'push' -and $payload.deleted -is [bool] -and !$payload.deleted
$allowed = @()
if ($ref -ceq 'refs/heads/main') {
    if ($push) {
        $allowed = 'release-preflight', 'runtime'
    } elseif ($env:GITHUB_EVENT_NAME -ceq 'workflow_dispatch') {
        $allowed = 'release-preflight', 'runtime', 'release'
    } elseif ($env:GITHUB_EVENT_NAME -ceq 'schedule') {
        # The nightly prerelease: release.yml's schedule, on main's commit.
        $allowed = @('release')
    }
} elseif ($env:GITHUB_EVENT_NAME -ceq 'pull_request' -and $ref -cmatch '\Arefs/pull/[0-9]+/merge\z' -and
          $payload.pull_request.head.repo.id -eq 1494010421 -and $payload.pull_request.base.ref -ceq 'main') {
    # A pull request into main from a branch of this repository, which only its maintainer can push.
    $allowed = @('runtime')
} elseif ($env:GITHUB_EVENT_NAME -ceq 'merge_group' -and
          $ref -cmatch '\Arefs/heads/gh-readonly-queue/main/pr-[0-9]+-[0-9a-f]{40}\z') {
    # The merge queue's candidate for main: the maintainer put the pull request in the queue.
    $allowed = @('runtime')
} elseif ($push -and $payload.created -is [bool] -and $payload.created -and
          $ref -cmatch '\Arefs/tags/v[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?\z') {
    $allowed = @('release')
}
foreach ($name in $allowed) {
    if ($env:GITHUB_WORKFLOW_REF -ceq "beordle/vmia/.github/workflows/$name.yml@$ref") {
        Write-Output 'VMIA runner accepted trusted job'
        return
    }
}
throw 'VMIA runner rejected event, ref or workflow'
