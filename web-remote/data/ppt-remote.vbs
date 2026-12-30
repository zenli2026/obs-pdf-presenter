' obs-web-remote: control running PowerPoint slideshow via COM (late binding)
' usage: cscript //nologo ppt-remote.vbs next|prev|status|goto [slide]
' prints one line of JSON

Dim act, slideArg
act = "status"
slideArg = 0
If WScript.Arguments.Length >= 1 Then act = LCase(WScript.Arguments(0))
If WScript.Arguments.Length >= 2 Then slideArg = CLng(WScript.Arguments(1))

Dim app
Set app = Nothing
On Error Resume Next
Set app = GetObject(, "PowerPoint.Application")
If Err.Number <> 0 Then
    Err.Clear
    Set app = GetObject(, "Kwpp.Application")
End If
If Err.Number <> 0 Then Err.Clear
On Error GoTo 0

If app Is Nothing Then
    WScript.Echo "{""ok"":false,""err"":""no_powerpoint""}"
    WScript.Quit 0
End If

Dim shows, view, page, total, win
On Error Resume Next
Set shows = app.SlideShowWindows
If Err.Number <> 0 Or shows Is Nothing Then
    Err.Clear
    WScript.Echo "{""ok"":false,""err"":""no_slideshow""}"
    WScript.Quit 0
End If
If shows.Count < 1 Then
    WScript.Echo "{""ok"":false,""err"":""no_slideshow""}"
    WScript.Quit 0
End If

Set win = shows.Item(1)
Set view = win.View
If Err.Number <> 0 Then
    Err.Clear
    WScript.Echo "{""ok"":false,""err"":""no_slideshow""}"
    WScript.Quit 0
End If

If act = "next" Then view.Next
If act = "prev" Then view.Previous
If act = "first" Then view.First
If act = "last" Then view.Last
If act = "goto" Then
    If slideArg > 0 Then view.GotoSlide slideArg
End If
If Err.Number <> 0 Then
    Dim m
    m = Replace(Replace(Err.Description, """", "'"), vbCrLf, " ")
    Err.Clear
    WScript.Echo "{""ok"":false,""err"":""com_error"",""msg"":""" & m & """}"
    WScript.Quit 0
End If

page = 0
total = 0
page = view.CurrentShowPosition
If Err.Number <> 0 Then page = 0
Err.Clear
total = win.Presentation.Slides.Count
If Err.Number <> 0 Then total = 0
Err.Clear

WScript.Echo "{""ok"":true,""page"":" & page & ",""total"":" & total & "}"
