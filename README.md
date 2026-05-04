# VirtualDisk

Storport 仮想ミニポートの RAM ディスクドライバーです。

## インストール

管理者権限の PowerShell またはコマンドプロンプトで、`devcon.exe` と `VirtualDisk.inf` があるフォルダーに移動して実行します。

```powershell
.\devcon.exe install VirtualDisk.inf ROOT\VirtualDisk
```

## アンインストール

管理者権限の PowerShell で実行します。

まずデバイスを削除します。

```powershell
.\devcon.exe remove ROOT\VirtualDisk
```

次に、`VirtualDisk.inf` に対応する `oemNN.inf` を自動で調べて、ドライバーストアから削除します。

```powershell
$drivers = Get-WindowsDriver -Online |
    Where-Object { (Split-Path $_.OriginalFileName -Leaf) -ieq "VirtualDisk.inf" }

if (-not $drivers) {
    Write-Host "VirtualDisk.inf はドライバーストアに見つかりませんでした。"
}
else {
    $drivers | ForEach-Object {
        Write-Host "Delete driver package:" $_.Driver
        .\devcon.exe dp_delete $_.Driver
    }
}
```

`Get-WindowsDriver` の `Driver` 欄に表示される値が `oem24.inf` のような公開名です。この番号は環境やインストール回数で変わるため、固定値として書かずに上のコマンドで取得します。

確認だけしたい場合は、次のコマンドで対応する公開名を表示できます。

```powershell
Get-WindowsDriver -Online |
    Where-Object { (Split-Path $_.OriginalFileName -Leaf) -ieq "VirtualDisk.inf" } |
    Select-Object Driver, OriginalFileName, ProviderName, Version
```
