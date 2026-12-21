$ErrorActionPreference = 'Stop'
try {
    Import-Module ServerManager -ErrorAction Stop

    function Get-FeatureState($f) {
        if ($null -eq $f.InstallState -or '' -eq [string]$f.InstallState) {
            if ($f.Installed) { 'Installed' } else { 'NotInstalled' }
        } else {
            [string]$f.InstallState
        }
    }

    $features = @(Get-WindowsFeature -ErrorAction Stop | Where-Object {
        $available = ($_.InstallState -eq 'Available') -or
            ((($null -eq $_.InstallState) -or ('' -eq [string]$_.InstallState)) -and -not $_.Installed)
        ($mask -eq 0) -or
            (($mask -band 1) -and $_.Installed) -or
            (($mask -band 2) -and -not $_.Installed) -or
            (($mask -band 4) -and $available) -or
            (($mask -band 8) -and -not $available)
    } | Sort-Object -Property @{Expression={if ((Get-FeatureState $_) -eq 'Installed') { 0 } else { 1 }}},
                              @{Expression={Get-FeatureState $_}}, Name)

    $width = 50
    foreach ($f in $features) {
        $name = ('' + $f.Name) -replace '[\r\n\t]', ' '
        if ($name.Length -gt $width) { $width = $name.Length }
    }
    'FeatureName'.PadRight($width) + '  State'
    if ($features.Count -eq 0) {
        if ($mask -eq 0) { '(No Windows Server features returned)' }
        else { '(No matching Windows Server features)' }
    }
    foreach ($f in $features) {
        $name = ('' + $f.Name) -replace '[\r\n\t]', ' '
        $state = Get-FeatureState $f
        $name.PadRight($width) + '  ' + (('' + $state) -replace '[\r\n\t]', ' ')
    }
} catch {
    'Windows features error: ' + ($_.Exception.Message -replace '[\r\n\t]', ' ')
}
