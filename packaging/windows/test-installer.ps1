# Requires PowerShell 7 on a disposable, elevated Windows x64 runner.
param(
    [Parameter(Mandatory)][string]$Installer,
    [Parameter(Mandatory)][string]$UserInstaller,
    [Parameter(Mandatory)][string]$MachineInstaller
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

function Invoke-Setup([string]$Path, [string[]]$Options = @()) {
    $logFile = Join-Path $env:TEMP ("archiver-{0}.log" -f [guid]::NewGuid())
    $arguments = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', ('/LOG="{0}"' -f $logFile)) + $Options
    $process = Start-Process -FilePath $Path -ArgumentList $arguments -WindowStyle Hidden -Wait -PassThru
    if ($process.ExitCode -ne 0) {
        if (Test-Path -LiteralPath $logFile) { Get-Content -LiteralPath $logFile -Tail 30 }
        throw "$Path exited with $($process.ExitCode)"
    }
}

function Assert-Absent([string[]]$Paths) {
    foreach ($path in $Paths) {
        if (Test-Path -LiteralPath $path) { throw "Unexpected existing path: $path" }
    }
}

function Assert-Gui([string]$Title, [string]$Arguments) {
    $options = @{ FilePath = $target; NoNewWindow = $true; PassThru = $true }
    if ($Arguments) { $options.ArgumentList = $Arguments }
    $gui = Start-Process @options
    try {
        $deadline = [datetime]::UtcNow.AddSeconds(20)
        do {
            Start-Sleep -Milliseconds 100
            $gui.Refresh()
        } until ($gui.HasExited -or $gui.MainWindowTitle -eq $Title -or [datetime]::UtcNow -ge $deadline)
        if ($gui.MainWindowTitle -ne $Title) { throw "Expected GUI '$Title', got '$($gui.MainWindowTitle)'" }
        if (-not $gui.CloseMainWindow() -or -not $gui.WaitForExit(10000)) { throw 'GUI did not close normally' }
    } finally {
        if (-not $gui.HasExited) { $gui.Kill() }
    }
}

function Invoke-ExplorerAction([string]$ItemPath, [string]$MenuLabel, [string]$ExpectedPath) {
    $item = $shell.NameSpace([IO.Path]::GetDirectoryName($ItemPath)).ParseName([IO.Path]::GetFileName($ItemPath))
    $verbs = @($item.Verbs())
    $matches = @($verbs | Where-Object { $_.Name.Replace('&', '') -eq $MenuLabel })
    if ($matches.Count -ne 1) { throw "Menu '$MenuLabel' missing or ambiguous for '$ItemPath'. Found: $($verbs.Name -join ', ')" }
    $matches[0].DoIt()
    $deadline = [datetime]::UtcNow.AddSeconds(20)
    while (-not (Test-Path -LiteralPath $ExpectedPath -PathType Leaf)) {
        if ([datetime]::UtcNow -ge $deadline) { throw "Menu '$MenuLabel' did not produce '$ExpectedPath'" }
        Start-Sleep -Milliseconds 100
    }
}

function Get-RegValue([string]$Path, [string]$Name = '') {
    $key = Get-Item -LiteralPath $Path -ErrorAction SilentlyContinue
    if ($key) { $key.GetValue($Name) }
}

$userPrograms = Join-Path $env:LOCALAPPDATA 'Programs'
$installDir = Join-Path $userPrograms 'archiver'
$oldUserDir = Join-Path $userPrograms 'Archiver C++20'
$oldMachineDir = Join-Path $env:ProgramFiles 'Archiver'
$programsMenu = [Environment]::GetFolderPath('Programs')
$oldShortcut = Join-Path $programsMenu 'Archiver C++20/Archiver C++20.lnk'
$shortcut = Join-Path $programsMenu 'Archiver/Archiver.lnk'
$uninstallSubkey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall'
$userInstallKey = "HKCU:\$uninstallSubkey\{790DF926-7940-49CA-B1A8-94BC8DB880AD}_is1"
$machineInstallKey = "HKLM:\$uninstallSubkey\{E9391B8B-3BDD-4E60-887C-A7FC10B785B1}_is1"
Assert-Absent @($oldUserDir, $oldMachineDir, $installDir, $oldShortcut, $shortcut, $userInstallKey, $machineInstallKey)
$runnerPrincipal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $runnerPrincipal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'The legacy machine-wide installation fixture requires an elevated disposable runner.'
}
Invoke-Setup $MachineInstaller @('/ALLUSERS')
Invoke-Setup $UserInstaller
if ((Get-RegValue $machineInstallKey 'DisplayVersion') -ne '0.7.1' -or
    (Get-RegValue $userInstallKey 'DisplayVersion') -ne '1.0.0' -or -not (Test-Path -LiteralPath $oldShortcut)) {
    throw 'Could not establish both previous installations'
}

# An uninstall must remove its files while preserving files added by the user.
$userFile = Join-Path $oldUserDir 'keep.txt'
[IO.File]::WriteAllText($userFile, 'user data')
$classes = 'HKCU:\Software\Classes'
$zipOpenWith = "$classes\.zip\OpenWithProgids"
$unrelatedHandler = 'ArchiverInstallerTest.OtherHandler'
$otherHandlers = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Software\Classes\.zip\OpenWithProgids')
try { $otherHandlers.SetValue($unrelatedHandler, '') } finally { $otherHandlers.Dispose() }
$zipChoice = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.zip\UserChoice'
$priorChoice = Get-RegValue $zipChoice 'ProgId'
$zipDefault = Get-RegValue 'Registry::HKEY_CLASSES_ROOT\.zip'

Invoke-Setup $Installer
Assert-Absent @($machineInstallKey, (Join-Path $oldMachineDir 'archiver.exe'), (Join-Path $oldUserDir 'archiver.exe'), $oldShortcut)
if ([IO.File]::ReadAllText($userFile) -ne 'user data') { throw 'Upgrade changed a user-owned file' }
if ((Get-RegValue $userInstallKey 'InstallLocation').TrimEnd('\') -ne $installDir -or
    (Get-RegValue $userInstallKey 'DisplayName') -notmatch '^Archiver( version)? [\d.]+$') { throw 'Unexpected new installation path or name' }
if ((Get-RegValue $zipChoice 'ProgId') -ne $priorChoice -or
    ($zipDefault -and (Get-RegValue 'Registry::HKEY_CLASSES_ROOT\.zip') -ne $zipDefault)) {
    throw 'Upgrade replaced the existing ZIP handler'
}

$target = (New-Object -ComObject WScript.Shell).CreateShortcut($shortcut).TargetPath
if ($target -ne (Join-Path $installDir 'archiver.exe')) { throw "Unexpected shortcut target: $target" }
Assert-Gui 'Archiver'

$extensions = '.zip', '.jar', '.tar', '.tgz', '.tbz', '.tbz2', '.tzst', '.gz', '.bz2', '.zst', '.zstd'
$progId = 'Archiver.Archive'
$capabilities = 'Software\Archiver\Capabilities'
$registeredApps = 'HKCU:\Software\RegisteredApplications'
if ((Get-RegValue $registeredApps 'Archiver') -ne $capabilities) { throw 'Missing Default Apps registration' }
$progIdKey = "$classes\$progId"
$openCommand = Get-RegValue "$progIdKey\shell\open\command"
if ($openCommand -ne ('"{0}" --open "%1"' -f $target)) { throw "Unexpected Open With command: $openCommand" }
$compressKeys = "$classes\*\shell\Archiver.Compress", "$classes\Directory\shell\Archiver.Compress"
$extractKeys = foreach ($ext in $extensions) {
    if ((Get-Item -LiteralPath "$classes\$ext\OpenWithProgids").GetValueNames() -notcontains $progId -or
        (Get-RegValue "HKCU:\$capabilities\FileAssociations" $ext) -ne $progId) { throw "Missing $ext association" }
    "$classes\SystemFileAssociations\$ext\shell\Archiver.Extract"
}
foreach ($key in $compressKeys + $extractKeys) {
    if (-not (Test-Path -LiteralPath "$key\command")) { throw "Missing shell action under $key" }
}

# Use Explorer's verb objects on real shell items, including Unicode and spaces.
$tempDir = (New-Item -ItemType Directory -Path (Join-Path $env:TEMP ([guid]::NewGuid().ToString()))).FullName
$sourceDir = (New-Item -ItemType Directory -Path (Join-Path $tempDir '測試 資料')).FullName
$source = Join-Path $sourceDir '筆記 01.txt'
[IO.File]::WriteAllText($source, 'Archiver 安裝測試')
$shell = New-Object -ComObject Shell.Application
$compressLabel = 'Archiver：壓縮成 ZIP'
Invoke-ExplorerAction $source $compressLabel "$source.zip"
$firstHash = (Get-FileHash -LiteralPath "$source.zip").Hash
Invoke-ExplorerAction $source $compressLabel "$source (2).zip"
if ((Get-FileHash -LiteralPath "$source.zip").Hash -ne $firstHash) { throw 'Repeated compression overwrote the first ZIP' }
Invoke-ExplorerAction $sourceDir $compressLabel "$sourceDir.zip"
$archive = Join-Path $tempDir '檔案 測試.zip'
Move-Item -LiteralPath "$source.zip" -Destination $archive
Assert-Gui "Archiver - $([IO.Path]::GetFileName($archive))" ('--open "{0}"' -f $archive)
$extracted = Join-Path $tempDir '檔案 測試/筆記 01.txt'
Invoke-ExplorerAction $archive 'Archiver：解壓縮到資料夾' $extracted
if ((Get-FileHash -LiteralPath $source).Hash -ne (Get-FileHash -LiteralPath $extracted).Hash) { throw 'Explorer ZIP round trip changed the contents' }
[IO.File]::WriteAllText($extracted, 'edited after extraction')
Invoke-ExplorerAction $archive 'Archiver：解壓縮到資料夾' (Join-Path $tempDir '檔案 測試 (2)/筆記 01.txt')
if ([IO.File]::ReadAllText($extracted) -ne 'edited after extraction') { throw 'Repeated extraction overwrote an edited file' }
# Keep the packaged CLI integrity check independent of the interactive shell.
Copy-Item -LiteralPath "$sourceDir.zip" -Destination (Join-Path $tempDir 'folder.zip')
Push-Location -LiteralPath $tempDir
try { & (Join-Path $installDir 'rarc.exe') t folder.zip } finally { Pop-Location }

Invoke-Setup (Join-Path $installDir 'unins000.exe')
Assert-Absent (@($installDir, $shortcut, $userInstallKey, $progIdKey, "HKCU:\$capabilities") + $compressKeys + $extractKeys)
foreach ($ext in $extensions) {
    $openWith = Get-Item -LiteralPath "$classes\$ext\OpenWithProgids" -ErrorAction SilentlyContinue
    if ($openWith -and $openWith.GetValueNames() -contains $progId) { throw "Uninstall left $ext pointing to Archiver" }
    if ((Get-RegValue "$classes\$ext") -eq $progId) { throw "Uninstall left the Archiver default for $ext" }
}
if ((Get-RegValue $registeredApps 'Archiver') -or
    (Get-RegValue $zipChoice 'ProgId') -ne $priorChoice -or
    (Get-Item -LiteralPath $zipOpenWith).GetValueNames() -notcontains $unrelatedHandler) {
    throw 'Uninstall did not preserve the unrelated handlers and the user choice'
}
