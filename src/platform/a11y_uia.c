// Accessibilità su Windows (U7): i nodi del fotogramma (a11y_frame.c) serviti a Narrator / NVDA con UI Automation.
// Incluso da win32.c. La finestra risponde a WM_GETOBJECT con un frammento radice (UiaReturnRawElementProvider);
// ogni nodo è un oggetto COM con il suo indice nel fotogramma servito. UIA chiama i provider sul thread della
// finestra (niente ProviderOptions_UseComThreading), quindi niente lock: è lo stesso thread che disegna.
// Il primo WM_GETOBJECT accende la raccolta (g_axf.on) e chiede un ridisegno: senza lettore non costa nulla.

#include <uiautomation.h>
#include <stddef.h>

typedef struct {
    IRawElementProviderSimple       s;
    IRawElementProviderFragment     f;
    IRawElementProviderFragmentRoot r;
    IInvokeProvider                 i;
    IValueProvider                  v;
    ISelectionItemProvider          si;
    LONG ref;
    int  idx;                       // 0 = finestra, altrimenti l'id del nodo (a11y_frame.c)
} AxProv;

#define AXP(p, m) ((AxProv*)((char*)(p) - offsetof(AxProv, m)))

static HWND g_ax_hwnd;

// uiautomationcore caricata a runtime e GUID scritti qui: il mingw di Ubuntu (make dist) non ha né la sua
// libreria d'importazione né questi IID in libuuid
static const IID AX_IID_SIMPLE = {0xd6dd68d1,0x86fd,0x4332,{0x86,0x66,0x9a,0xbe,0xde,0xa2,0xd2,0x4c}};
static const IID AX_IID_FRAGMENT = {0xf7063da8,0x8359,0x439c,{0x92,0x97,0xbb,0xc5,0x29,0x9a,0x7d,0x87}};
static const IID AX_IID_ROOT = {0x620ce2a5,0xab8f,0x40a9,{0x86,0xcb,0xde,0x3c,0x75,0x59,0x9b,0x58}};
static const IID AX_IID_INVOKE = {0x54fcb24b,0xe18e,0x47a2,{0xb4,0xd3,0xec,0xcb,0xe7,0x75,0x99,0xa2}};
static const IID AX_IID_VALUE = {0xc7935180,0x6fb3,0x4201,{0xb1,0x74,0x7d,0xf7,0x3a,0xdb,0xf6,0x4a}};
static const IID AX_IID_SELITEM = {0x2acad808,0xb2d4,0x452d,{0xa4,0x07,0x91,0xff,0x1a,0xd1,0x67,0xb2}};

typedef HRESULT (WINAPI *AxHostFn)(HWND, IRawElementProviderSimple**);
typedef LRESULT (WINAPI *AxReturnFn)(HWND, WPARAM, LPARAM, IRawElementProviderSimple*);
typedef BOOL (WINAPI *AxListenFn)(void);
typedef HRESULT (WINAPI *AxRaiseFn)(IRawElementProviderSimple*, EVENTID);
static AxHostFn ax_host_fn;
static AxReturnFn ax_return_fn;
static AxListenFn ax_listen_fn;
static AxRaiseFn ax_raise_fn;

static bool ax_load(void) {
    static int st;                            // 0 = da provare, 1 = c'è, -1 = manca
    if (!st) {
        HMODULE m = LoadLibraryW(L"uiautomationcore.dll");
        if (m) {
            ax_host_fn = (AxHostFn)(void*)GetProcAddress(m, "UiaHostProviderFromHwnd");
            ax_return_fn = (AxReturnFn)(void*)GetProcAddress(m, "UiaReturnRawElementProvider");
            ax_listen_fn = (AxListenFn)(void*)GetProcAddress(m, "UiaClientsAreListening");
            ax_raise_fn = (AxRaiseFn)(void*)GetProcAddress(m, "UiaRaiseAutomationEvent");
        }
        st = ax_host_fn && ax_return_fn && ax_listen_fn && ax_raise_fn ? 1 : -1;
    }
    return st > 0;
}
static AxProv* ax_prov(int idx);

// un nodo che non c'è più (il fotogramma è cambiato): il client rilegge l'albero
static bool ax_stale(const AxProv* p) { return p->idx > 0 && !ax_node(p->idx); }

static HRESULT ax_qi(AxProv* p, REFIID riid, void** out) {
    const A11yNode* n = ax_node(p->idx);
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &AX_IID_SIMPLE)) *out = &p->s;
    else if (IsEqualIID(riid, &AX_IID_FRAGMENT)) *out = &p->f;
    else if (IsEqualIID(riid, &AX_IID_ROOT) && p->idx == 0) *out = &p->r;
    else if (IsEqualIID(riid, &AX_IID_INVOKE) && n && ax_clickable(n->role)) *out = &p->i;
    else if (IsEqualIID(riid, &AX_IID_VALUE) && n && n->role == A11Y_TEXT) *out = &p->v;
    else if (IsEqualIID(riid, &AX_IID_SELITEM) && n && n->role == A11Y_TAB) *out = &p->si;
    else { *out = NULL; return E_NOINTERFACE; }
    InterlockedIncrement(&p->ref);
    return S_OK;
}
static ULONG ax_addref(AxProv* p) { return (ULONG)InterlockedIncrement(&p->ref); }
static ULONG ax_release(AxProv* p) {
    LONG r = InterlockedDecrement(&p->ref);
    if (!r) free(p);
    return (ULONG)r;
}

static BSTR ax_bstr(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    BSTR b = SysAllocStringLen(NULL, n > 0 ? (UINT)n - 1 : 0);
    if (b && n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, b, n);
    return b;
}

// -- IRawElementProviderSimple --

#define AX_UNK(T, m) \
    static HRESULT STDMETHODCALLTYPE m##_qi(T* t, REFIID riid, void** o) { return ax_qi(AXP(t, m), riid, o); } \
    static ULONG STDMETHODCALLTYPE m##_addref(T* t) { return ax_addref(AXP(t, m)); } \
    static ULONG STDMETHODCALLTYPE m##_release(T* t) { return ax_release(AXP(t, m)); }
AX_UNK(IRawElementProviderSimple, s)
AX_UNK(IRawElementProviderFragment, f)
AX_UNK(IRawElementProviderFragmentRoot, r)
AX_UNK(IInvokeProvider, i)
AX_UNK(IValueProvider, v)
AX_UNK(ISelectionItemProvider, si)

static HRESULT STDMETHODCALLTYPE s_options(IRawElementProviderSimple* t, enum ProviderOptions* ret) {
    (void)t; *ret = ProviderOptions_ServerSideProvider;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE s_pattern(IRawElementProviderSimple* t, PATTERNID id, IUnknown** ret) {
    AxProv* p = AXP(t, s);
    *ret = NULL;
    if (ax_stale(p)) return UIA_E_ELEMENTNOTAVAILABLE;
    const A11yNode* n = ax_node(p->idx);
    if (!n) return S_OK;
    if (id == UIA_InvokePatternId && ax_clickable(n->role)) *ret = (IUnknown*)&p->i;
    else if (id == UIA_ValuePatternId && n->role == A11Y_TEXT) *ret = (IUnknown*)&p->v;
    // UIA legge IsSelected solo da chi offre SelectionItem: senza, la scheda attiva risulta sempre non selezionata
    else if (id == UIA_SelectionItemPatternId && n->role == A11Y_TAB) *ret = (IUnknown*)&p->si;
    if (*ret) ax_addref(p);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE s_property(IRawElementProviderSimple* t, PROPERTYID id, VARIANT* ret) {
    AxProv* p = AXP(t, s);
    VariantInit(ret);
    if (ax_stale(p)) return UIA_E_ELEMENTNOTAVAILABLE;
    const A11yNode* n = ax_node(p->idx);
    if (!n) return S_OK;                    // la finestra: nome e tipo li dà il provider dell'HWND
    static const LONG type[] = { [A11Y_LABEL] = UIA_TextControlTypeId, [A11Y_BUTTON] = UIA_ButtonControlTypeId,
                                 [A11Y_TEXT] = UIA_EditControlTypeId, [A11Y_TAB] = UIA_TabItemControlTypeId,
                                 [A11Y_TABLE] = UIA_DataGridControlTypeId, [A11Y_TREE] = UIA_TreeControlTypeId,
                                 [A11Y_MENU_ITEM] = UIA_MenuItemControlTypeId };
    switch (id) {
        case UIA_ControlTypePropertyId: ret->vt = VT_I4; ret->lVal = type[n->role]; break;
        case UIA_NamePropertyId: ret->vt = VT_BSTR; ret->bstrVal = ax_bstr(ax_str(&g_axf.pub, n->name)); break;
        case UIA_IsEnabledPropertyId: ret->vt = VT_BOOL; ret->boolVal = n->flags & A11Y_DISABLED ? VARIANT_FALSE : VARIANT_TRUE; break;
        case UIA_HasKeyboardFocusPropertyId: ret->vt = VT_BOOL; ret->boolVal = n->flags & A11Y_FOCUSED ? VARIANT_TRUE : VARIANT_FALSE; break;
        case UIA_IsKeyboardFocusablePropertyId:
            ret->vt = VT_BOOL;
            ret->boolVal = n->role == A11Y_TEXT || n->role == A11Y_BUTTON || (n->flags & A11Y_FOCUSED) ? VARIANT_TRUE : VARIANT_FALSE;
            break;
        case UIA_SelectionItemIsSelectedPropertyId:
            ret->vt = VT_BOOL; ret->boolVal = n->flags & A11Y_SELECTED ? VARIANT_TRUE : VARIANT_FALSE; break;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE s_host(IRawElementProviderSimple* t, IRawElementProviderSimple** ret) {
    *ret = NULL;
    return AXP(t, s)->idx == 0 ? ax_host_fn(g_ax_hwnd, ret) : S_OK;
}

static IRawElementProviderSimpleVtbl s_vt = { s_qi, s_addref, s_release, s_options, s_pattern, s_property, s_host };

// -- IRawElementProviderFragment --

static IRawElementProviderFragment* ax_frag(int idx) {
    AxProv* p = ax_prov(idx);
    return p ? &p->f : NULL;
}

static HRESULT STDMETHODCALLTYPE f_navigate(IRawElementProviderFragment* t, enum NavigateDirection d, IRawElementProviderFragment** ret) {
    AxProv* p = AXP(t, f);
    *ret = NULL;
    if (ax_stale(p)) return UIA_E_ELEMENTNOTAVAILABLE;
    int to = -1, n = ax_nchild(p->idx), par = p->idx ? ax_parent(p->idx) : -1;
    if (d == NavigateDirection_FirstChild && n) to = ax_child(p->idx, 0);
    else if (d == NavigateDirection_LastChild && n) to = ax_child(p->idx, n - 1);
    else if (d == NavigateDirection_Parent && p->idx) to = par;
    else if ((d == NavigateDirection_NextSibling || d == NavigateDirection_PreviousSibling) && p->idx) {
        int i = ax_index_in_parent(p->idx) + (d == NavigateDirection_NextSibling ? 1 : -1);
        to = i >= 0 ? ax_child(par, i) : -1;
    }
    if (to >= 0) *ret = ax_frag(to);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE f_runtime_id(IRawElementProviderFragment* t, SAFEARRAY** ret) {
    AxProv* p = AXP(t, f);
    *ret = NULL;
    if (ax_stale(p)) return UIA_E_ELEMENTNOTAVAILABLE;
    if (p->idx == 0) return S_OK;           // la radice prende l'id dell'HWND
    SAFEARRAY* a = SafeArrayCreateVector(VT_I4, 0, 2);
    if (!a) return E_OUTOFMEMORY;
    LONG at = 0, v = UiaAppendRuntimeId;
    SafeArrayPutElement(a, &at, &v);
    at = 1; v = p->idx;
    SafeArrayPutElement(a, &at, &v);
    *ret = a;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE f_bounds(IRawElementProviderFragment* t, struct UiaRect* ret) {
    AxProv* p = AXP(t, f);
    memset(ret, 0, sizeof(*ret));
    if (ax_stale(p)) return UIA_E_ELEMENTNOTAVAILABLE;
    const A11yNode* n = ax_node(p->idx);
    if (!n || !g_win) return S_OK;          // la finestra: lo dice il provider dell'HWND
    POINT o = { SC(g_win, n->r.x), SC(g_win, n->r.y) };
    ClientToScreen(g_ax_hwnd, &o);
    ret->left = o.x; ret->top = o.y;
    ret->width = SC(g_win, n->r.w); ret->height = SC(g_win, n->r.h);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE f_embedded(IRawElementProviderFragment* t, SAFEARRAY** ret) { (void)t; *ret = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE f_set_focus(IRawElementProviderFragment* t) { return ax_stale(AXP(t, f)) ? UIA_E_ELEMENTNOTAVAILABLE : S_OK; }

static HRESULT STDMETHODCALLTYPE f_root(IRawElementProviderFragment* t, IRawElementProviderFragmentRoot** ret) {
    (void)t;
    AxProv* p = ax_prov(0);
    *ret = p ? &p->r : NULL;
    return p ? S_OK : E_OUTOFMEMORY;
}

static IRawElementProviderFragmentVtbl f_vt = { f_qi, f_addref, f_release, f_navigate, f_runtime_id, f_bounds,
                                                f_embedded, f_set_focus, f_root };

// -- IRawElementProviderFragmentRoot --

static HRESULT STDMETHODCALLTYPE r_from_point(IRawElementProviderFragmentRoot* t, double x, double y, IRawElementProviderFragment** ret) {
    (void)t;
    *ret = NULL;
    if (!g_win) return S_OK;
    POINT pt = { (LONG)x, (LONG)y };
    ScreenToClient(g_ax_hwnd, &pt);
    int lx = UNSC(g_win, pt.x), ly = UNSC(g_win, pt.y);
    for (int k = g_axf.pub.count - 1; k >= 0; k--) {     // l'ultimo disegnato è quello sopra
        Rect r = g_axf.pub.n[k].r;
        if (lx >= r.x && lx < r.x + r.w && ly >= r.y && ly < r.y + r.h) { *ret = ax_frag(ax_obj(k)); break; }
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE r_focus(IRawElementProviderFragmentRoot* t, IRawElementProviderFragment** ret) {
    (void)t;
    *ret = ax_node(g_axf.focus) ? ax_frag(g_axf.focus) : NULL;
    return S_OK;
}

static IRawElementProviderFragmentRootVtbl r_vt = { r_qi, r_addref, r_release, r_from_point, r_focus };

// -- IInvokeProvider / IValueProvider --

static HRESULT STDMETHODCALLTYPE i_invoke(IInvokeProvider* t) {
    AxProv* p = AXP(t, i);
    if (!ax_node(p->idx)) return UIA_E_ELEMENTNOTAVAILABLE;
    ax_click(p->idx);
    PostMessageW(g_ax_hwnd, WM_NULL, 0, 0);    // sveglia il ciclo se aspetta messaggi
    return S_OK;
}

static IInvokeProviderVtbl i_vt = { i_qi, i_addref, i_release, i_invoke };

static HRESULT STDMETHODCALLTYPE v_set(IValueProvider* t, LPCWSTR val) {
    int obj = AXP(t, v)->idx;
    if (!ax_node(obj)) return UIA_E_ELEMENTNOTAVAILABLE;
    if (!val) return E_INVALIDARG;
    int len = WideCharToMultiByte(CP_UTF8, 0, val, -1, NULL, 0, NULL, NULL);
    char* s = len > 0 ? malloc((size_t)len) : NULL;
    if (!s) return E_OUTOFMEMORY;
    WideCharToMultiByte(CP_UTF8, 0, val, -1, s, len, NULL, NULL);
    bool ok = ax_set_text(obj, s);
    free(s);
    if (!ok) return UIA_E_ELEMENTNOTENABLED;
    PostMessageW(g_ax_hwnd, WM_NULL, 0, 0);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE v_get(IValueProvider* t, BSTR* ret) {
    const A11yNode* n = ax_node(AXP(t, v)->idx);
    *ret = NULL;
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    *ret = ax_bstr(ax_str(&g_axf.pub, n->text));
    return *ret ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE v_readonly(IValueProvider* t, WINBOOL* ret) { (void)t; *ret = FALSE; return S_OK; }

static IValueProviderVtbl v_vt = { v_qi, v_addref, v_release, v_set, v_get, v_readonly };

// -- ISelectionItemProvider (schede) --

static HRESULT STDMETHODCALLTYPE si_select(ISelectionItemProvider* t) {
    AxProv* p = AXP(t, si);
    if (!ax_node(p->idx)) return UIA_E_ELEMENTNOTAVAILABLE;
    ax_click(p->idx);
    PostMessageW(g_ax_hwnd, WM_NULL, 0, 0);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE si_remove(ISelectionItemProvider* t) { (void)t; return UIA_E_INVALIDOPERATION; }

static HRESULT STDMETHODCALLTYPE si_is(ISelectionItemProvider* t, WINBOOL* ret) {
    const A11yNode* n = ax_node(AXP(t, si)->idx);
    *ret = FALSE;
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    *ret = (n->flags & A11Y_SELECTED) ? TRUE : FALSE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE si_container(ISelectionItemProvider* t, IRawElementProviderSimple** ret) {
    (void)t; *ret = NULL; return S_OK;
}

static ISelectionItemProviderVtbl si_vt = { si_qi, si_addref, si_release, si_select, si_select, si_remove, si_is, si_container };

static AxProv* ax_prov(int idx) {
    AxProv* p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->s.lpVtbl = &s_vt; p->f.lpVtbl = &f_vt; p->r.lpVtbl = &r_vt; p->i.lpVtbl = &i_vt; p->v.lpVtbl = &v_vt; p->si.lpVtbl = &si_vt;
    p->ref = 1; p->idx = idx;
    return p;
}

// WM_GETOBJECT: la radice UIA della finestra; 0 se il messaggio non è per UIA o l'accessibilità è spenta
static LRESULT ax_get_object(PlatformWindow* win, HWND hwnd, WPARAM wp, LPARAM lp, bool* handled) {
    *handled = false;
    if ((LONG)lp != UiaRootObjectId) return 0;
    const char* env = getenv("SEGVAULT_A11Y");
    if ((env && !strcmp(env, "0")) || !ax_load()) return 0;
    AxProv* root = ax_prov(0);
    if (!root) return 0;
    g_ax_hwnd = hwnd;
    if (!g_axf.on) {                          // primo lettore: si comincia a raccogliere dal prossimo disegno
        g_axf.on = true;
        sEvent e = {0};
        e.type = EVT_PAINT;
        push_event(win, &e);
    }
    LRESULT r = ax_return_fn(hwnd, wp, lp, &root->s);
    ax_release(root);
    *handled = true;
    return r;
}

// fine fotogramma: il nuovo elenco diventa quello servito; il fuoco spostato si annuncia
static void ax_present(void) {
    if (!ax_swap() || !ax_load() || !ax_listen_fn()) return;
    AxProv* p = ax_prov(g_axf.focus);
    if (!p) return;
    ax_raise_fn(&p->s, UIA_AutomationFocusChangedEventId);
    ax_release(p);
}
