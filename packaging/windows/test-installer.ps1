# Run on a disposable Windows runner with a clean user profile.
param([Parameter(Mandatory)][string]$Installer)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$installDir = Join-Path $env:LOCALAPPDATA 'Programs/Archiver C++20'
$shortcut = Join-Path ([Environment]::GetFolderPath('Programs')) 'Archiver C++20/Archiver C++20.lnk'
if ((Test-Path $installDir) -or (Test-Path $shortcut)) { throw 'Archiver is already installed' }
$silent = '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART'
$setup = Start-Process $Installer -ArgumentList $silent -Wait -PassThru
if ($setup.ExitCode -ne 0) { throw "Setup exited with $($setup.ExitCode)" }

$target = (New-Object -ComObject WScript.Shell).CreateShortcut($shortcut).TargetPath
if ($target -ne (Join-Path $installDir 'archiver.exe')) { throw "Unexpected shortcut target: $target" }
$gui = Start-Process $target -NoNewWindow -PassThru
try {
    $deadline = [datetime]::UtcNow.AddSeconds(20)
    do {
        Start-Sleep -Milliseconds 250
        $gui.Refresh()
    } until ($gui.HasExited -or $gui.MainWindowTitle -eq 'Archiver C++20' -or [datetime]::UtcNow -ge $deadline)
    if ($gui.HasExited -or $gui.MainWindowTitle -ne 'Archiver C++20') { throw 'GUI window did not open' }
    if (-not $gui.CloseMainWindow() -or -not $gui.WaitForExit(10000)) { throw 'GUI did not close normally' }
} finally {
    if (-not $gui.HasExited) { $gui.Kill() }
}

$cli = Join-Path $installDir 'rarc.exe'
$tempDir = New-Item -ItemType Directory -Path (Join-Path $env:TEMP ([guid]::NewGuid().ToString()))
Push-Location $tempDir
try {
    Set-Content -LiteralPath 'sample file.txt' -Value 'Archiver 安裝測試' -NoNewline
    & $cli c sample.zip 'sample file.txt'
    & $cli t sample.zip
    & $cli x sample.zip -o unpacked
    if ((Get-FileHash 'sample file.txt').Hash -ne (Get-FileHash 'unpacked/sample file.txt').Hash) {
        throw 'Extracted contents do not match the source'
    }
} finally {
    Pop-Location
}

$uninstaller = Join-Path $installDir 'unins000.exe'
$uninstall = Start-Process $uninstaller -ArgumentList $silent -Wait -PassThru
if ($uninstall.ExitCode -ne 0) { throw "Uninstaller exited with $($uninstall.ExitCode)" }
if ((Test-Path $installDir) -or (Test-Path $shortcut)) { throw 'Uninstall left the install directory or shortcut' }
