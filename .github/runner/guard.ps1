# Install outside the checkout. Only the native Windows jobs use this runner.
$ErrorActionPreference = 'Stop'
$payload = Get-Content -LiteralPath $env:GITHUB_EVENT_PATH -Raw -Encoding UTF8 | ConvertFrom-Json
$ref = $env:GITHUB_REF
if ($payload.repository.id -ne 1494010421 -or $payload.repository.private -isnot [bool] -or
    !$payload.repository.private -or $env:GITHUB_REPOSITORY -cne 'beordle/vmia' -or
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
    }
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
