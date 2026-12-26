<#
.SYNOPSIS
  Download Microsoft's debug symbols (.pdb) for a Windows file, so a crash address in it can be
  named (the r8slog stack). Runs on the PC (it needs the internet). Example:
      .\Get-Pdb.ps1 D:\woa\logs\<time>\r8s-dxgmms2.sys
  The .pdb lands next to the file.
#>
param([Parameter(Mandatory)][string]$File)

$b = [IO.File]::ReadAllBytes($File)
$pe = [BitConverter]::ToInt32($b, 0x3C); $opt = $pe + 24
$magic = [BitConverter]::ToUInt16($b, $opt)
$dd = $opt + $(if ($magic -eq 0x20B) { 112 } else { 96 })
$dbgRva = [BitConverter]::ToUInt32($b, $dd + 48); $dbgSize = [BitConverter]::ToUInt32($b, $dd + 52)
$nsec = [BitConverter]::ToUInt16($b, $pe + 6); $optSize = [BitConverter]::ToUInt16($b, $pe + 20)
function RvaToOff([uint32]$r) {
    for ($i = 0; $i -lt $nsec; $i++) {
        $o = $opt + $optSize + 40 * $i
        $vs = [BitConverter]::ToUInt32($b, $o + 8); $va = [BitConverter]::ToUInt32($b, $o + 12)
        $rs = [BitConverter]::ToUInt32($b, $o + 16); $ra = [BitConverter]::ToUInt32($b, $o + 20)
        if ($r -ge $va -and $r -lt $va + [Math]::Max($vs, $rs)) { return $ra + $r - $va }
    }
    throw "RVA 0x$('{0:X}' -f $r) not in any section"
}
$o = RvaToOff $dbgRva
for ($i = 0; $i -lt $dbgSize / 28; $i++) {
    $e = $o + 28 * $i
    if ([BitConverter]::ToUInt32($b, $e + 12) -ne 2) { continue }      # IMAGE_DEBUG_TYPE_CODEVIEW
    $p = [BitConverter]::ToUInt32($b, $e + 24)
    $guid = New-Object Guid (,[byte[]]$b[($p + 4)..($p + 19)])
    $age = [BitConverter]::ToUInt32($b, $p + 20)
    $end = [Array]::IndexOf($b, [byte]0, $p + 24)
    $name = [Text.Encoding]::ASCII.GetString($b, $p + 24, $end - $p - 24)
    $id = $guid.ToString("N").ToUpper() + ('{0:X}' -f $age)
    $url = "https://msdl.microsoft.com/download/symbols/$name/$id/$name"
    $out = Join-Path (Split-Path $File) $name
    Write-Host "==> $url"
    Invoke-WebRequest $url -OutFile $out -UserAgent "Microsoft-Symbol-Server/10.0.0.0"
    Write-Host "Saved $out ($((Get-Item $out).Length) bytes)" -ForegroundColor Green
    exit 0
}
throw "no CodeView record in $File"
