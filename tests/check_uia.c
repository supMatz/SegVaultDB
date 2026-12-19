// U7: legge l'albero UI Automation di segvault.exe come fa Narrator e preme la scheda "Designer" con Invoke.
//   make test-uia   (wine con un DISPLAY, oppure su Windows con WIN_RUN=)
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <uiautomation.h>
#include <stdio.h>
#include <wchar.h>

static DWORD g_pid;
static HWND g_hwnd;

static BOOL CALLBACK find_win(HWND h, LPARAM lp) {
    (void)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == g_pid && IsWindowVisible(h)) { g_hwnd = h; return FALSE; }
    return TRUE;
}

typedef struct { int run, edit, unnamed, total; IUIAutomationElement* designer; BOOL selected; } Scan;

static void scan(IUIAutomation* ua, IUIAutomationElement* root, Scan* s) {
    memset(s, 0, sizeof *s);
    IUIAutomationCondition* all = NULL;
    IUIAutomationElementArray* arr = NULL;
    IUIAutomation_CreateTrueCondition(ua, &all);
    if (FAILED(IUIAutomationElement_FindAll(root, TreeScope_Descendants, all, &arr)) || !arr) { IUIAutomationCondition_Release(all); return; }
    int n = 0;
    IUIAutomationElementArray_get_Length(arr, &n);
    s->total = n;
    for (int i = 0; i < n; i++) {
        IUIAutomationElement* e = NULL;
        IUIAutomationElementArray_GetElement(arr, i, &e);
        CONTROLTYPEID t = 0;
        BSTR name = NULL;
        IUIAutomationElement_get_CurrentControlType(e, &t);
        IUIAutomationElement_get_CurrentName(e, &name);
        int named = name && name[0];
        if (t == UIA_ButtonControlTypeId && !named) s->unnamed++;
        if (t == UIA_ButtonControlTypeId && named && !wcscmp(name, L"Run")) s->run++;
        if (t == UIA_EditControlTypeId) s->edit++;
        if (t == UIA_TabItemControlTypeId && named && !wcscmp(name, L"Designer") && !s->designer) {
            VARIANT v; VariantInit(&v);
            IUIAutomationElement_GetCurrentPropertyValue(e, UIA_SelectionItemIsSelectedPropertyId, &v);
            s->selected = v.vt == VT_BOOL && v.boolVal == VARIANT_TRUE;
            s->designer = e;
            IUIAutomationElement_AddRef(e);
        }
        SysFreeString(name);
        IUIAutomationElement_Release(e);
    }
    IUIAutomationElementArray_Release(arr);
    IUIAutomationCondition_Release(all);
}

static int fail(PROCESS_INFORMATION* pi, const char* why) {
    printf("check_uia: %s\n", why);
    TerminateProcess(pi->hProcess, 1);
    return 1;
}

int main(int argc, char** argv) {
    const char* exe = argc > 1 ? argv[1] : "segvault.exe";
    char tmp[MAX_PATH], dir[MAX_PATH + 32], path[MAX_PATH + 32], cmd[3 * MAX_PATH];
    GetTempPathA(sizeof tmp, tmp);
    snprintf(dir, sizeof dir, "%ssegvault-uia-%lu", tmp, GetCurrentProcessId());
    CreateDirectoryA(dir, NULL);
    snprintf(path, sizeof path, "%s\\ui", dir);   CreateDirectoryA(path, NULL);
    SetEnvironmentVariableA("SEGVAULT_UI_SCRIPT", path);
    snprintf(path, sizeof path, "%s\\ui\\cmd", dir);
    FILE* f = fopen(path, "w");
    if (!f) { printf("check_uia: cannot write %s\n", path); return 1; }
    fputs("wait 1000\nmode editor\n", f);
    fclose(f);
    snprintf(path, sizeof path, "%s\\home", dir); CreateDirectoryA(path, NULL);
    SetEnvironmentVariableA("USERPROFILE", path);
    SetEnvironmentVariableA("APPDATA", path);
    SetEnvironmentVariableA("LOCALAPPDATA", path);
    snprintf(cmd, sizeof cmd, "\"%s\" \"%s\\data\"", exe, dir);   // mai ./data: è quella vera dell'utente

    STARTUPINFOA si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("check_uia: cannot start %s\n", exe); return 1; }
    g_pid = pi.dwProcessId;
    for (int i = 0; i < 300 && !g_hwnd; i++) { Sleep(100); EnumWindows(find_win, 0); }
    if (!g_hwnd) return fail(&pi, "no SegVault window");

    IUIAutomation* ua = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, &IID_IUIAutomation, (void**)&ua)))
        return fail(&pi, "no UI Automation client");
    IUIAutomationElement* root = NULL;
    if (FAILED(IUIAutomation_ElementFromHandle(ua, g_hwnd, &root)) || !root) return fail(&pi, "no element for the window");

    Scan s = { 0 };
    for (int i = 0; i < 150; i++) {   // il primo WM_GETOBJECT accende il modello: i nodi arrivano al frame dopo
        if (s.designer) IUIAutomationElement_Release(s.designer);
        scan(ua, root, &s);
        if (s.run && s.designer && s.edit) break;
        Sleep(100);
    }
    char why[256];
    if (!s.run || !s.designer || !s.edit || s.unnamed) {
        snprintf(why, sizeof why, "%d nodes: Run button %d, Designer tab %d, edit %d, unnamed buttons %d",
                 s.total, s.run, s.designer != NULL, s.edit, s.unnamed);
        return fail(&pi, why);
    }
    IUIAutomationInvokePattern* inv = NULL;
    HRESULT hr = IUIAutomationElement_GetCurrentPatternAs(s.designer, UIA_InvokePatternId, &IID_IUIAutomationInvokePattern, (void**)&inv);
    // shortcut: wine 11 ha i pattern e IsSelected del client UIA come stub: lì solo albero, nomi e tipi; Invoke lo prova Windows in CI
    if (hr == E_NOTIMPL && GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) {
        printf("OK: SegVault is readable through UI Automation (%d nodes; Invoke not checked: wine has no UIA patterns)\n", s.total);
        TerminateProcess(pi.hProcess, 0);
        return 0;
    }
    if (FAILED(hr) || !inv) {
        snprintf(why, sizeof why, "the Designer tab has no Invoke pattern (0x%08lx)", (unsigned long)hr);
        return fail(&pi, why);
    }
    if (s.selected) return fail(&pi, "the Designer tab is already selected before Invoke");
    IUIAutomationInvokePattern_Invoke(inv);
    IUIAutomationInvokePattern_Release(inv);
    int total = s.total;
    for (int i = 0; i < 50; i++) {
        Sleep(100);
        IUIAutomationElement_Release(s.designer);
        scan(ua, root, &s);
        if (s.designer && s.selected) break;
    }
    if (!s.designer || !s.selected) return fail(&pi, "invoking the Designer tab through UI Automation did not switch page");
    printf("OK: SegVault is readable and usable through UI Automation (%d nodes)\n", total);
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    return 0;
}
