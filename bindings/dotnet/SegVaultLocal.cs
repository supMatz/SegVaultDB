// SegVault in-process per .NET (EC1): P/Invoke su libsegvault.so, risposta JSON letta con System.Text.Json.
//   using var db = SegVaultLocal.Open("/percorso/dati");
//   db.Execute("INSERT INTO t VALUES (?, ?)", 1, "anna");
//   foreach (var row in db.Execute("SELECT * FROM t").GetProperty("rows").EnumerateArray()) ...
// shortcut: non provato qui (nessun SDK dotnet sulla macchina di sviluppo né in CI); aggiungere una prova quando c'è un runner con dotnet.
using System;
using System.Runtime.InteropServices;
using System.Text.Json;

public sealed class SegVaultException : Exception
{
    public int? Statement { get; }
    public int? Line { get; }
    public SegVaultException(string message, int? statement = null, int? line = null) : base(message) { Statement = statement; Line = line; }
}

public sealed class SegVaultLocal : IDisposable
{
    const string Lib = "segvault";   // libsegvault.so su Linux

    [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)] static extern int svdb_open([MarshalAs(UnmanagedType.LPUTF8Str)] string dir);
    [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)] static extern IntPtr svdb_errmsg();
    [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)] static extern IntPtr svdb_query([MarshalAs(UnmanagedType.LPUTF8Str)] string sql, [MarshalAs(UnmanagedType.LPUTF8Str)] string? paramsJson);
    [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)] static extern void svdb_free(IntPtr p);
    [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)] static extern void svdb_close();

    bool open;
    SegVaultLocal() { open = true; }

    // Il motore è uno per processo: Open una sola volta.
    public static SegVaultLocal Open(string dir)
    {
        if (svdb_open(dir) != 0) throw new SegVaultException(Marshal.PtrToStringUTF8(svdb_errmsg()) ?? "cannot open");
        return new SegVaultLocal();
    }

    // Tutti i risultati: un elemento di "results" per statement (columns/rows oppure rows_affected/last_insert_id).
    public JsonElement Run(string sql, params object?[] args)
    {
        if (!open) throw new SegVaultException("connection closed");
        IntPtr raw = svdb_query(sql, args.Length == 0 ? null : JsonSerializer.Serialize(args));
        if (raw == IntPtr.Zero) throw new SegVaultException("out of memory");
        string text;
        try { text = Marshal.PtrToStringUTF8(raw) ?? "{}"; } finally { svdb_free(raw); }
        JsonElement root = JsonDocument.Parse(text).RootElement;
        if (!root.GetProperty("ok").GetBoolean())
        {
            JsonElement e = root.GetProperty("error");
            throw new SegVaultException(e.GetProperty("message").GetString() ?? "",
                e.TryGetProperty("statement", out var s) ? s.GetInt32() : null,
                e.TryGetProperty("line", out var l) ? l.GetInt32() : null);
        }
        return root.GetProperty("results");
    }

    // L'ultimo risultato.
    public JsonElement Execute(string sql, params object?[] args)
    {
        JsonElement r = Run(sql, args);
        int n = r.GetArrayLength();
        return n > 0 ? r[n - 1] : default;
    }

    public void Dispose() { if (open) { svdb_close(); open = false; } }
}
