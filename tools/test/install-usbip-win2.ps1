$ErrorActionPreference = 'Stop'

$arch = [Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant()
$testDataPath = Join-Path $PSScriptRoot "$arch\test_data"
$installers = @(Get-ChildItem -LiteralPath $testDataPath -Filter "USBip-*-$arch.exe" -File)
if ($installers.Count -ne 1) {
    throw "Expected one USB/IP installer in $testDataPath, found $($installers.Count)."
}

$installer = $installers[0]
$version = $installer.VersionInfo.ProductVersion.Trim()
$cli = Join-Path $env:ProgramFiles 'USBip\usbip.exe'

if (-not (Test-Path -LiteralPath $cli -PathType Leaf) -or (& $cli --version) -ne $version -or $LASTEXITCODE -ne 0) {
    $setup = Start-Process -FilePath $installer.FullName -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-' -Wait -PassThru
    if ($setup.ExitCode -ne 0) {
        throw "USB/IP installer exit code: $($setup.ExitCode)"
    }
}

if ((& $cli --version) -ne $version -or $LASTEXITCODE -ne 0) {
    throw "Expected usbip-win2 $version"
}

& $cli port > $null
if ($LASTEXITCODE -ne 0) {
    throw 'USB/IP controller is not ready.'
}