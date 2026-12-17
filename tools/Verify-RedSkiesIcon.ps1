param(
    [string]$Exe = (Join-Path $PSScriptRoot '..\out\build\release\RedSkies.exe'),
    [string]$Icon = (Join-Path $PSScriptRoot '..\res\RedSkies.ico')
)
$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$Icon = (Resolve-Path -LiteralPath $Icon).Path
if (-not ('RedSkiesIconVerifier' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
public static class RedSkiesIconVerifier {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern IntPtr LoadLibraryExW(string file, IntPtr reserved, uint flags);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool FreeLibrary(IntPtr module);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern IntPtr FindResourceW(IntPtr module, IntPtr name, IntPtr type);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern uint SizeofResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern IntPtr LoadResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32.dll")]
    static extern IntPtr LockResource(IntPtr resource);
    static byte[] ReadResource(IntPtr m, int type, int id) {
        IntPtr r = FindResourceW(m, (IntPtr)id, (IntPtr)type);
        if (r == IntPtr.Zero) throw new Exception("Missing PE resource: type " + type + ", ID " + id);
        uint size = SizeofResource(m,r);
        IntPtr p = LockResource(LoadResource(m,r));
        if (p == IntPtr.Zero || size == 0 || size > Int32.MaxValue) throw new Exception("Unreadable resource");
        byte[] b = new byte[(int)size]; Marshal.Copy(p,b,0,b.Length); return b;
    }
    public static int Verify(string exe, string ico) {
        byte[] b = File.ReadAllBytes(ico);
        if (b.Length < 6 || BitConverter.ToUInt16(b,0) != 0 || BitConverter.ToUInt16(b,2) != 1)
            throw new Exception("Invalid ICO");
        int count = BitConverter.ToUInt16(b,4);
        if (count == 0 || 6 + count * 16 > b.Length) throw new Exception("Invalid ICO directory");
        IntPtr m = LoadLibraryExW(exe, IntPtr.Zero, 2); // map as data, do not execute the game
        if (m == IntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        try {
            byte[] g = ReadResource(m,14,1); // RT_GROUP_ICON, ID 1
            if (g.Length < 6 || BitConverter.ToUInt16(g,2) != 1 || BitConverter.ToUInt16(g,4) != count || g.Length < 6+count*14)
                throw new Exception("EXE icon group does not match the ICO directory");
            bool[] matched = new bool[count];
            for (int i=0;i<count;i++) {
                int a=6+16*i;
                int size=checked((int)BitConverter.ToUInt32(b,a+8));
                int offset=checked((int)BitConverter.ToUInt32(b,a+12));
                if (size<=0 || offset<0 || offset>b.Length-size) throw new Exception("Invalid ICO image bounds");
                bool found=false;
                for (int j=0;j<count;j++) {
                    if (matched[j]) continue;
                    int t=6+j*14;
                    if (g[t]!=b[a] || g[t+1]!=b[a+1] || BitConverter.ToUInt32(g,t+8)!=(uint)size) continue;
                    byte[] embedded=ReadResource(m,3,BitConverter.ToUInt16(g,t+12));
                    if (embedded.Length!=size) continue;
                    bool same=true;
                    for(int k=0;k<size;k++) if(embedded[k]!=b[offset+k]) {same=false;break;}
                    if(same) {matched[j]=true;found=true;break;}
                }
                if(!found) throw new Exception("Embedded icon image differs from source ICO (entry " + i + ")");
            }
            return count;
        } finally {FreeLibrary(m);}
    }
}
'@
}
try {
    $count = [RedSkiesIconVerifier]::Verify($Exe,$Icon)
    Write-Host "PASS: All $count icon images match the executable's resource ID 1." -ForegroundColor Green
    Write-Host $Exe
} catch {
    Write-Error "Icon verification failed: $($_.Exception.Message)"
    exit 1
}
