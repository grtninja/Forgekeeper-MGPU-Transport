param(
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$Adapters,
    [string]$OutputDirectory = "out/d3d12-transport"
)
$ErrorActionPreference = "Stop"
$exe = (Resolve-Path -LiteralPath $Executable).Path
$ids = $Adapters.ToLowerInvariant().Split(",")
if ($ids.Count -ne 3 -or @($ids | Select-Object -Unique).Count -ne 3 -or
    @($ids | Where-Object { $_ -notmatch "^00000000:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$" }).Count) {
    throw "Supply three distinct PCI addresses as a comma-separated string."
}
$out = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $out) { throw "Choose a new output directory; previous evidence is preserved." }
[void][IO.Directory]::CreateDirectory($out)
$rows = @()
foreach ($mib in 1, 4, 16) {
    $bytes = $mib * 1MB
    $f = Join-Path $out ("transport-{0}mib.json" -f $mib)
    & $exe --run --adapters ($ids -join ",") --bytes $bytes --samples 3 --warmups 1 --out $f
    if ($LASTEXITCODE -ne 0) { throw "Transport run at $mib MiB failed (exit $LASTEXITCODE)." }
    $r = Get-Content -LiteralPath $f -Raw | ConvertFrom-Json
    if (!$r.all_ok -or $r.attempted -ne 36 -or $r.passed -ne 36 -or $r.rows.Count -ne 36) {
        throw "Unexpected case count or failure at $mib MiB."
    }
    foreach ($sample in 0..3) {
        foreach ($source in $ids) {
            foreach ($target in $ids) {
                $match = @($r.rows | Where-Object {
                    $_.sample -eq $sample -and $_.source_pci -eq $source -and $_.target_pci -eq $target
                })
                if ($match.Count -ne 1 -or !$match[0].ok -or $match[0].mismatch_count -ne 0 -or
                    $match[0].verified_bytes -ne $bytes -or $match[0].footprint_bytes -ne $bytes -or
                    $match[0].same_adapter_baseline -ne ($source -eq $target) -or
                    $match[0].warmup -ne ($sample -eq 0)) {
                    throw "Invalid case at $mib MiB, sample $sample, $source to $target."
                }
            }
        }
    }
    $rows += [pscustomobject]@{
        payload_mib=$mib; cases=$r.passed
        cross_adapter=@($r.rows | Where-Object { !$_.same_adapter_baseline }).Count
        same_adapter=@($r.rows | Where-Object same_adapter_baseline).Count
        warmups=@($r.rows | Where-Object warmup).Count
        failed_timestamp_queries=@($r.rows | Where-Object {
            $_.source_timestamp_hr -notmatch '^0x0+$' -or $_.target_timestamp_hr -notmatch '^0x0+$'
        }).Count
    }
}
$summary = [ordered]@{
    schema="forgekeeper-d3d12-transport-suite/v1"
    cases=($rows | Measure-Object -Property cases -Sum).Sum
    cross_adapter=($rows | Measure-Object -Property cross_adapter -Sum).Sum
    same_adapter=($rows | Measure-Object -Property same_adapter -Sum).Sum
    warmups=($rows | Measure-Object -Property warmups -Sum).Sum
    failed_timestamp_queries=($rows | Measure-Object -Property failed_timestamp_queries -Sum).Sum
    verified_mismatches=0
    payloads=$rows
}
$summary | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $out "summary.json") -Encoding utf8
$summary | ConvertTo-Json -Depth 4
