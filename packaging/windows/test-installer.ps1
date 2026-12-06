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

# Cascading SubCommands menus are not exposed through FolderItem.Verbs(), so run
# the registered command line exactly as Explorer would, with %1 substituted.
function Invoke-MenuCommand([string]$MenuKey, [string]$ItemPath, [string]$ExpectedPath) {
    $command = Get-RegValue "$MenuKey\command"
    if ($command -notmatch '^"([^"]+)"\s+(.*)$') { throw "Unexpected menu command under ${MenuKey}: $command" }
    $arguments = $Matches[2].Replace('%1', $ItemPath)
    $process = Start-Process -FilePath $Matches[1] -ArgumentList $arguments -Wait -PassThru
    if ($process.ExitCode -ne 0) { throw "Menu command under $MenuKey exited with $($process.ExitCode)" }
    $deadline = [datetime]::UtcNow.AddSeconds(20)
    while (-not (Test-Path -LiteralPath $ExpectedPath -PathType Leaf)) {
        if ([datetime]::UtcNow -ge $deadline) { throw "Menu command under $MenuKey did not produce '$ExpectedPath'" }
        Start-Sleep -Milliseconds 100
    }
}

function Assert-Menu([string]$MenuKey, [string[]]$Verbs) {
    if ((Get-RegValue $MenuKey 'MUIVerb') -ne 'Archiver' -or (Get-RegValue $MenuKey 'SubCommands') -ne '') {
        throw "Missing Archiver cascade menu under $MenuKey"
    }
    foreach ($verb in $Verbs) {
        if (-not (Test-Path -LiteralPath "$MenuKey\shell\$verb\command")) { throw "Missing menu verb $verb under $MenuKey" }
    }
    if ((Get-RegValue "$MenuKey\shell\80_hash" 'MUIVerb') -cne 'CRC / SHA') {
        throw "Unexpected checksum menu label under $MenuKey"
    }
}

function Get-RegValue([string]$Path, [string]$Name = '') {
    $key = Get-Item -LiteralPath $Path -ErrorAction SilentlyContinue
    if ($key) { $key.GetValue($Name) }
}

function Add-FlatVerb([string]$Path, [string]$Label, [string]$Exe, [string]$Flag, [string]$IconExe = $Exe) {
    $key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey($Path.Substring('HKCU:\'.Length))
    try {
        $key.SetValue('MUIVerb', $Label)
        $key.SetValue('Icon', ('"{0}",0' -f $IconExe))
        $key.SetValue('MultiSelectModel', 'Single')
        $command = $key.CreateSubKey('command')
        try { $command.SetValue('', ('"{0}" {1} "%1"' -f $Exe, $Flag)) }
        finally { $command.Dispose() }
    } finally { $key.Dispose() }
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
$classes = 'HKCU:\Software\Classes'
$extensions = '.zip', '.jar', '.tar', '.tgz', '.tbz', '.tbz2', '.tzst', '.gz', '.bz2', '.zst', '.zstd'
$addVerbs = '60_add', '70_add_zip', '80_hash\shell\10_crc32', '80_hash\shell\20_sha256'
$fileMenu = "$classes\*\shell\Archiver"
$directoryFlat = "$classes\Directory\shell\Archiver.Compress"
$zipFlat = "$classes\SystemFileAssociations\.zip\shell\Archiver.Extract"
$legacyKeys = @("$classes\*\shell\Archiver.Compress", $directoryFlat) +
    @($extensions | ForEach-Object { "$classes\SystemFileAssociations\$_\shell\Archiver.Extract" })
$initialPaths = @($oldUserDir, $oldMachineDir, $installDir, $oldShortcut, $shortcut, $userInstallKey, $machineInstallKey)
Assert-Absent ($initialPaths + $legacyKeys + @($fileMenu))
$runnerPrincipal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $runnerPrincipal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'The legacy machine-wide installation fixture requires an elevated disposable runner.'
}

# Exercise fresh installation before the two published upgrade fixtures.
Invoke-Setup $Installer
Assert-Absent $legacyKeys
Assert-Menu $fileMenu $addVerbs
Write-Host 'Fresh installation registered the cascade without flat verbs.'

# Seed the v1.2 registry layout for a moved copy and the currently installed path.
# The former executable is intentionally absent. A same-named foreign handler
# also uses familiar metadata, so only the complete matching command proves ownership.
$installedExe = Join-Path $installDir 'archiver.exe'
$previousExe = Join-Path $userPrograms '舊 Archiver 預覽\archiver.exe'
Assert-Absent @($previousExe)
$owner = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Software\Archiver')
try { $owner.SetValue('ShellExecutable', $previousExe) } finally { $owner.Dispose() }
Add-FlatVerb $directoryFlat 'Archiver：壓縮成 ZIP' $previousExe '--shell-compress'
Add-FlatVerb $zipFlat 'Archiver：解壓縮到資料夾' $installedExe '--shell-extract'
$foreignParent = 'Software\Classes\SystemFileAssociations\.tar\shell'
$foreignFlat = "HKCU:\$foreignParent\Archiver.Extract"
$foreignExe = Join-Path $env:TEMP 'Separate archive tool\other.exe'
Add-FlatVerb $foreignFlat 'Archiver：解壓縮到資料夾' $foreignExe '--shell-extract' $installedExe
$checkForeign = {
    if ((Get-RegValue "$foreignFlat\command") -cne ('"{0}" --shell-extract "%1"' -f $foreignExe) -or
        (Get-RegValue $foreignFlat 'Icon') -cne ('"{0}",0' -f $installedExe) -or
        (Get-RegValue $foreignFlat 'MUIVerb') -cne 'Archiver：解壓縮到資料夾' -or
        (Get-RegValue $foreignFlat 'MultiSelectModel') -cne 'Single') {
        throw 'Archiver changed a conflicting third-party flat verb'
    }
}
if ((Get-RegValue "$directoryFlat\command") -cne ('"{0}" --shell-compress "%1"' -f $previousExe) -or
    (Get-RegValue "$zipFlat\command") -cne ('"{0}" --shell-extract "%1"' -f $installedExe)) {
    throw 'Could not establish stale Archiver flat verbs'
}
& $checkForeign
$registration = Start-Process -FilePath $installedExe -ArgumentList '--register-shell' -WindowStyle Hidden -Wait -PassThru
if ($registration.ExitCode -ne 0) { throw "Explorer registration exited with $($registration.ExitCode)" }
Assert-Absent @($directoryFlat, $zipFlat)
& $checkForeign
Invoke-Setup (Join-Path $installDir 'unins000.exe')
Assert-Absent ($initialPaths + @($fileMenu))
& $checkForeign
$foreignRoot = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey($foreignParent, $true)
try {
    $entry = $foreignRoot.OpenSubKey('Archiver.Extract', $true)
    try { $entry.DeleteSubKey('command') } finally { $entry.Dispose() }
    $foreignRoot.DeleteSubKey('Archiver.Extract')
} finally { $foreignRoot.Dispose() }
Write-Host 'Direct registration migrated both owned paths and preserved the conflicting handler.'

Invoke-Setup $MachineInstaller @('/ALLUSERS')
Invoke-Setup $UserInstaller
if ((Get-RegValue $machineInstallKey 'DisplayVersion') -ne '0.7.1' -or
    (Get-RegValue $userInstallKey 'DisplayVersion') -ne '1.0.0' -or -not (Test-Path -LiteralPath $oldShortcut)) {
    throw 'Could not establish both previous installations'
}

# An uninstall must remove its files while preserving files added by the user.
$userFile = Join-Path $oldUserDir 'keep.txt'
[IO.File]::WriteAllText($userFile, 'user data')
$zipOpenWith = "$classes\.zip\OpenWithProgids"
$unrelatedHandler = 'ArchiverInstallerTest.OtherHandler'
$otherHandlers = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Software\Classes\.zip\OpenWithProgids')
try { $otherHandlers.SetValue($unrelatedHandler, '') } finally { $otherHandlers.Dispose() }
$zipChoice = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.zip\UserChoice'
$priorChoice = Get-RegValue $zipChoice 'ProgId'
$zipDefault = Get-RegValue 'Registry::HKEY_CLASSES_ROOT\.zip'

Add-FlatVerb "$classes\*\shell\Archiver.Compress" 'Archiver：壓縮成 ZIP' $installedExe '--shell-compress'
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

$progId = 'Archiver.Archive'
$capabilities = 'Software\Archiver\Capabilities'
$registeredApps = 'HKCU:\Software\RegisteredApplications'
if ((Get-RegValue $registeredApps 'Archiver') -ne $capabilities) { throw 'Missing Default Apps registration' }
$progIdKey = "$classes\$progId"
$openCommand = Get-RegValue "$progIdKey\shell\open\command"
if ($openCommand -ne ('"{0}" --open "%1"' -f $target)) { throw "Unexpected Open With command: $openCommand" }
$archiveVerbs = @('10_open', '20_extract_files', '30_extract_here', '40_extract_folder', '50_test') + $addVerbs
$menuKeys = @($fileMenu, "$classes\Directory\shell\Archiver")
foreach ($key in $menuKeys) { Assert-Menu $key $addVerbs }
foreach ($ext in $extensions) {
    if ((Get-Item -LiteralPath "$classes\$ext\OpenWithProgids").GetValueNames() -notcontains $progId -or
        (Get-RegValue "HKCU:\$capabilities\FileAssociations" $ext) -ne $progId) { throw "Missing $ext association" }
    $menuKeys += "$classes\SystemFileAssociations\$ext\shell\Archiver"
    Assert-Menu $menuKeys[-1] $archiveVerbs
}
# The upgrade's post-install registration also removes a stale flat verb.
Assert-Absent $legacyKeys

# Run the registered menu commands on real items, including Unicode and spaces.
$tempDir = (New-Item -ItemType Directory -Path (Join-Path $env:TEMP ([guid]::NewGuid().ToString()))).FullName
$sourceDir = (New-Item -ItemType Directory -Path (Join-Path $tempDir '測試 資料')).FullName
$source = Join-Path $sourceDir '筆記 01.txt'
[IO.File]::WriteAllText($source, 'Archiver 安裝測試')
$addZip = "$fileMenu\shell\70_add_zip"
Invoke-MenuCommand $addZip $source "$source.zip"
$firstHash = (Get-FileHash -LiteralPath "$source.zip").Hash
Invoke-MenuCommand $addZip $source "$source (2).zip"
if ((Get-FileHash -LiteralPath "$source.zip").Hash -ne $firstHash) { throw 'Repeated compression overwrote the first ZIP' }
Invoke-MenuCommand "$classes\Directory\shell\Archiver\shell\70_add_zip" $sourceDir "$sourceDir.zip"
$archive = Join-Path $tempDir '檔案 測試.zip'
Move-Item -LiteralPath "$source.zip" -Destination $archive
Assert-Gui "Archiver - $([IO.Path]::GetFileName($archive))" ('--open "{0}"' -f $archive)
$zipMenu = "$classes\SystemFileAssociations\.zip\shell\Archiver\shell"
$extracted = Join-Path $tempDir '檔案 測試/筆記 01.txt'
Invoke-MenuCommand "$zipMenu\40_extract_folder" $archive $extracted
if ((Get-FileHash -LiteralPath $source).Hash -ne (Get-FileHash -LiteralPath $extracted).Hash) { throw 'Explorer ZIP round trip changed the contents' }
[IO.File]::WriteAllText($extracted, 'edited after extraction')
Invoke-MenuCommand "$zipMenu\40_extract_folder" $archive (Join-Path $tempDir '檔案 測試 (2)/筆記 01.txt')
if ([IO.File]::ReadAllText($extracted) -ne 'edited after extraction') { throw 'Repeated extraction overwrote an edited file' }
# Extract here renames on collision instead of overwriting.
$here = Join-Path $tempDir '筆記 01.txt'
Invoke-MenuCommand "$zipMenu\30_extract_here" $archive $here
[IO.File]::WriteAllText($here, 'edited after extract here')
Invoke-MenuCommand "$zipMenu\30_extract_here" $archive (Join-Path $tempDir '筆記 01 (2).txt')
if ([IO.File]::ReadAllText($here) -ne 'edited after extract here') { throw 'Extract here overwrote an existing file' }
# Keep the packaged CLI integrity check independent of the interactive shell.
Copy-Item -LiteralPath "$sourceDir.zip" -Destination (Join-Path $tempDir 'folder.zip')
Push-Location -LiteralPath $tempDir
try { & (Join-Path $installDir 'rarc.exe') t folder.zip } finally { Pop-Location }

Invoke-Setup (Join-Path $installDir 'unins000.exe')
Assert-Absent (@($installDir, $shortcut, $userInstallKey, $progIdKey, "HKCU:\$capabilities") + $menuKeys + $legacyKeys)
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
