<#
  unregister.ps1 -- 注销 vk_depth_shim 隐式层（删 HKLM 注册值，保留 manifest/DLL/日志）

  回滚方式：删掉 HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers 下值为 manifest 路径的那一项。
  如需彻底零风险：再删 <BaseDir>\ENABLE（层退化为纯透传），或删掉 build\vk_depth_shim.json。

  用法（在 src\vk_depth_shim 下）:
      powershell -ExecutionPolicy Bypass -File .\unregister.ps1
      powershell -ExecutionPolicy Bypass -File .\unregister.ps1 -Manifest 'D:\path\to\shimdir\vk_depth_shim.json'
#>
[CmdletBinding()]
param(
    [string]$Manifest = '',
    [string]$BaseDir = $(if ($env:DLSS5_SHIM_DIR) { $env:DLSS5_SHIM_DIR } else { 'C:\DLSS5DepthShim' })
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$key  = 'HKLM:\SOFTWARE\Khronos\Vulkan\ImplicitLayers'

if (-not $Manifest) { $Manifest = Join-Path $here 'build\vk_depth_shim.json' }
if (Test-Path $Manifest) { $Manifest = (Resolve-Path $Manifest).Path }

if (Test-Path $key) {
    $props = (Get-ItemProperty $key).PSObject.Properties | Where-Object { $_.Name -notlike 'PS*' }
    $hit = $props | Where-Object { $_.Name -eq $Manifest -or $_.Name -like '*vk_depth_shim*' }
    if ($hit) {
        foreach ($h in $hit) {
            Remove-ItemProperty -Path $key -Name $h.Name -Force
            Write-Host "== 已删除: $($h.Name)"
        }
    } else {
        Write-Host "== 未找到本层的注册项（$Manifest）"
    }
    Write-Host ""
    Write-Host "== 当前 HKLM ImplicitLayers:"
    (Get-ItemProperty $key).PSObject.Properties |
        Where-Object { $_.Name -notlike 'PS*' } |
        ForEach-Object { "   {0}  => {1}" -f $_.Name, $_.Value }
} else {
    Write-Host "== 键不存在: $key"
}

Write-Host ""
Write-Host "提示：注销后重启 MuMu 进程才会卸载层；ENABLE 开关文件在 $BaseDir"
