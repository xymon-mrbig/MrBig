$ErrorActionPreference = 'Stop'
$stage = 'loading IIS administration'
try {
    $dll = Join-Path $env:windir 'System32\inetsrv\Microsoft.Web.Administration.dll'
    $null = [Reflection.Assembly]::LoadFrom($dll)
    $a = New-Object Microsoft.Web.Administration.ServerManager
    $stage = 'reading IIS configuration'
    $config = $a.GetApplicationHostConfiguration()
    foreach ($kind in 'globalModules', 'modules') {
        $stage = 'reading ' + $kind
        try {
            $section = $config.GetSection('system.webServer/' + $kind)
            $collection = $section.GetCollection()
            foreach ($m in $collection) {
                $stage = 'reading ' + $kind + ' entry'
                try {
                    $n = $m.GetAttributeValue('name')
                    $stage = 'reading ' + $kind + ' entry ' + $n
                    $c = $m.GetAttributeValue('preCondition')
                    $v = '-'
                    if ($kind -eq 'globalModules') {
                        $i = $m.GetAttributeValue('image')
                        try {
                            $f = [Environment]::ExpandEnvironmentVariables($i)
                            if ($env:PROCESSOR_ARCHITECTURE -ne 'x86' -and $c -match 'bitness32') {
                                $f = $f -replace '(?i)\\system32\\', '\SysWOW64\'
                            }
                            $fv = [Diagnostics.FileVersionInfo]::GetVersionInfo($f).FileVersion
                            if ($fv) { $v = $fv }
                        } catch {}
                        (('IIS module', 'native', $n, $v, $c, $i |
                            ForEach-Object { ('' + $_) -replace '[\r\n\t]', ' ' }) -join [char]9)
                    } else {
                        $t = $m.GetAttributeValue('type')
                        if ($t) {
                            if ($t -match '(?i)(?:^|,)\s*Version\s*=\s*([^,]+)') { $v = $Matches[1].Trim() }
                            (('IIS module', 'managed', $n, $v, $c, $t |
                                ForEach-Object { ('' + $_) -replace '[\r\n\t]', ' ' }) -join [char]9)
                        }
                    }
                } catch {
                    'IIS modules error ' + $stage + ': ' + ($_.Exception.Message -replace '[\r\n\t]', ' ')
                }
            }
        } catch {
            'IIS modules error ' + $stage + ': ' + ($_.Exception.Message -replace '[\r\n\t]', ' ')
        }
    }
} catch {
    'IIS modules error ' + $stage + ': ' + ($_.Exception.Message -replace '[\r\n\t]', ' ')
} finally {
    if ($a) { $a.Dispose() }
}
