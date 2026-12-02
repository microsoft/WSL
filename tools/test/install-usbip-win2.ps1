$ErrorActionPreference = 'Stop'

$version = '0.9.8.1'
$cli = Join-Path $env:ProgramFiles 'USBip\usbip.exe'

if (-not (Test-Path -LiteralPath $cli -PathType Leaf) -or (& $cli --version) -ne $version -or $LASTEXITCODE -ne 0) {
    $arch = [Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant()
    $url = "https://github.com/vadimgrn/usbip-win2/releases/download/v.$version/USBip-$version-$arch.exe"
    $installer = Join-Path $env:TEMP ('USBip-{0}.exe' -f [guid]::NewGuid())
    try {
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $installer
        if ((Get-AuthenticodeSignature -LiteralPath $installer).Status -ne 'Valid') {
            throw 'Invalid USB/IP installer signature.'
        }

        $setup = Start-Process -FilePath $installer -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-' -Wait -PassThru
        if ($setup.ExitCode -ne 0) {
            throw "USB/IP installer exit code: $($setup.ExitCode)"
        }
    }
    finally {
        Remove-Item -LiteralPath $installer -Force -ErrorAction SilentlyContinue
    }
}

if ((& $cli --version) -ne $version -or $LASTEXITCODE -ne 0) {
    throw "Expected usbip-win2 $version"
}

& $cli port > $null
if ($LASTEXITCODE -ne 0) {
    throw 'USB/IP controller is not ready.'
}