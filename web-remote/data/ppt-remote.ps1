param(
    [string]$Action = "status",
    [int]$Slide = 0
)

# 通过 COM 操作正在放映的 PowerPoint / WPS 演示（不抢焦点、不需要窗口在前台）
# 输出一行 JSON 到 stdout：{"ok":true,"page":3,"total":12} 或 {"ok":false,"err":"..."}

$ErrorActionPreference = "Stop"

$app = $null
$kind = ""

foreach ($prog in @("PowerPoint.Application", "Kwpp.Application")) {
    try {
        $app = [Runtime.InteropServices.Marshal]::GetActiveObject($prog)
        if ($app) { $kind = $prog; break }
    } catch {
        $app = $null
    }
}

if (-not $app) {
    Write-Output '{"ok":false,"err":"no_powerpoint"}'
    exit 0
}

try {
    $shows = $app.SlideShowWindows
    if ($shows.Count -lt 1) {
        Write-Output '{"ok":false,"err":"no_slideshow"}'
        exit 0
    }

    $win = $shows.Item(1)
    $view = $win.View

    switch ($Action) {
        "next"  { $view.Next() }
        "prev"  { $view.Previous() }
        "goto"  { if ($Slide -gt 0) { $view.GotoSlide($Slide) } }
        "first" { $view.First() }
        "last"  { $view.Last() }
    }

    $page = [int]$view.CurrentShowPosition
    $total = 0
    try { $total = [int]$win.Presentation.Slides.Count } catch { $total = 0 }

    Write-Output ('{"ok":true,"page":' + $page + ',"total":' + $total + '}')
} catch {
    $msg = $_.Exception.Message -replace '"', "'"
    $msg = $msg -replace "[\r\n]", " "
    Write-Output ('{"ok":false,"err":"com_error","msg":"' + $msg + '"}')
}
