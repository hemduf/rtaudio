Invoke-WebRequest https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack43.zip -OutFile v.zip
Expand-Archive v.zip v
$c = (Get-AuthenticodeSignature (Get-ChildItem v/*.cat | Select-Object -First 1)).SignerCertificate
$s = New-Object System.Security.Cryptography.X509Certificates.X509Store('TrustedPublisher','LocalMachine')
$s.Open('ReadWrite'); $s.Add($c); $s.Close()
$p = Start-Process -FilePath v\VBCABLE_Setup_x64.exe -ArgumentList '-i','-h' -PassThru
$p.WaitForExit(90000)
Start-Service Audiosrv
Start-Sleep 5
foreach ($r in 'HKLM','HKCU') { $k = "${r}:\SOFTWARE\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\microphone"
  foreach ($p in $k, "$k\NonPackaged") { New-Item $p -Force -ErrorAction SilentlyContinue | Out-Null; Set-ItemProperty $p Value Allow } }