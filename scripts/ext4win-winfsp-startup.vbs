' ===========================================================================
'  ext4win-winfsp-startup.vbs - jalankan mount ext4 read-only tanpa jendela.
'  Dipanggil dari shortcut Startup (lihat install-winfsp-autostart.ps1).
' ===========================================================================
Option Explicit

Dim fso, shell, project, hiddenCmd
Set fso = CreateObject("Scripting.FileSystemObject")
Set shell = CreateObject("WScript.Shell")

project = fso.GetParentFolderName(fso.GetParentFolderName(WScript.ScriptFullName))
hiddenCmd = fso.BuildPath(fso.GetParentFolderName(WScript.ScriptFullName), "ext4win-winfsp-hidden.cmd")

If Not fso.FileExists(hiddenCmd) Then
    WScript.Quit 1
End If

shell.CurrentDirectory = project
shell.Run """" & hiddenCmd & """", 0, False
