#define COBJMACROS
#include "media_controls.h"
#include <roapi.h>
#include <initguid.h>
#include <systemmediatransportcontrolsinterop.h>

/* Zig supplies the desktop interop header but not windows.media.h. These are
   the C interface layouts through the last SDK method used by MyAmp. */
typedef struct MediaControls MediaControls;
typedef struct ButtonEvent ButtonEvent;
typedef struct ButtonHandler ButtonHandler;
typedef HRESULT (STDMETHODCALLTYPE *SetFlag)(MediaControls *, boolean);
typedef void (STDMETHODCALLTYPE *UnusedMethod)(void);
typedef struct {
    IInspectableVtbl base;
    UnusedMethod getStatus;
    HRESULT (STDMETHODCALLTYPE *setStatus)(MediaControls *, MediaStatus);
    UnusedMethod getDisplay, getSoundLevel, getEnabled;
    SetFlag setEnabled;
    UnusedMethod getPlay;
    SetFlag setPlay;
    UnusedMethod getStop, setStop, getPause;
    SetFlag setPause;
    UnusedMethod getRecord, setRecord, getForward, setForward, getRewind, setRewind, getPrevious;
    SetFlag setPrevious;
    UnusedMethod getNext;
    SetFlag setNext;
    UnusedMethod getChannelUp, setChannelUp, getChannelDown, setChannelDown;
    HRESULT (STDMETHODCALLTYPE *addButton)(MediaControls *, ButtonHandler *, INT64 *);
    HRESULT (STDMETHODCALLTYPE *removeButton)(MediaControls *, INT64);
} ControlsMethods;
struct MediaControls { const ControlsMethods *methods; };
typedef struct {
    IInspectableVtbl base;
    HRESULT (STDMETHODCALLTYPE *getButton)(ButtonEvent *, int *);
} EventMethods;
struct ButtonEvent { const EventMethods *methods; };
typedef struct {
    HRESULT (STDMETHODCALLTYPE *query)(ButtonHandler *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *addRef)(ButtonHandler *);
    ULONG (STDMETHODCALLTYPE *release)(ButtonHandler *);
    HRESULT (STDMETHODCALLTYPE *invoke)(ButtonHandler *, MediaControls *, ButtonEvent *);
} HandlerMethods;
struct ButtonHandler { const HandlerMethods *methods; PVOID volatile window; };

static const IID controlsIID = {0x99fa3ff4,0x1742,0x42a6,{0x90,0x2e,0x08,0x7d,0x41,0xf9,0x65,0xec}};
static const IID handlerIID = {0x0557e996,0x7b23,0x5bae,{0xaa,0x81,0xea,0x0d,0x67,0x11,0x43,0xa4}};
static HRESULT STDMETHODCALLTYPE handler_query(ButtonHandler *self, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IAgileObject) &&
        !IsEqualIID(iid, &handlerIID)) return E_NOINTERFACE;
    *out = self;
    self->methods->addRef(self);
    return S_OK;
}

/* This single stateless delegate lives for the lifetime of the process. */
static ULONG STDMETHODCALLTYPE handler_ref(ButtonHandler *self) { (void)self; return 1; }
static HRESULT STDMETHODCALLTYPE handler_invoke(ButtonHandler *self, MediaControls *sender, ButtonEvent *event) {
    HWND window = InterlockedCompareExchangePointer(&self->window, NULL, NULL);
    int button;
    (void)sender;
    if (window && SUCCEEDED(event->methods->getButton(event, &button)))
        PostMessageW(window, WM_MYAMP_MEDIA_BUTTON, (WPARAM)button, 0);
    return S_OK;
}
static const HandlerMethods handlerMethods = {handler_query, handler_ref, handler_ref, handler_invoke};
static ButtonHandler handler = {&handlerMethods, NULL};
static MediaControls *controls;
static INT64 token;
static BOOL subscribed, attempted;
static HMODULE runtime;
static void (WINAPI *uninitialize)(void);
static MediaStatus lastStatus = MEDIA_CLOSED;

void media_controls_close(void) {
    InterlockedExchangePointer(&handler.window, NULL);
    if (controls) {
        if (subscribed) controls->methods->removeButton(controls, token);
        controls->methods->setEnabled(controls, FALSE);
        controls->methods->base.Release((IInspectable *)controls);
        controls = NULL;
    }
    if (uninitialize) { uninitialize(); uninitialize = NULL; }
    if (runtime) { FreeLibrary(runtime); runtime = NULL; }
    subscribed = FALSE;
    lastStatus = MEDIA_CLOSED;
}

static BOOL open_controls(HWND window) {
    static const wchar_t name[] = L"Windows.Media.SystemMediaTransportControls";
    HSTRING_HEADER header;
    HSTRING className;
    ISystemMediaTransportControlsInterop *factory;
    HRESULT (WINAPI *initialize)(RO_INIT_TYPE);
    void (WINAPI *finish)(void);
    HRESULT (WINAPI *makeString)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);
    HRESULT (WINAPI *getFactory)(HSTRING, REFIID, void **);
    HRESULT hr;
    runtime = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!runtime) return FALSE;
    initialize = (void *)GetProcAddress(runtime, "RoInitialize");
    finish = (void *)GetProcAddress(runtime, "RoUninitialize");
    makeString = (void *)GetProcAddress(runtime, "WindowsCreateStringReference");
    getFactory = (void *)GetProcAddress(runtime, "RoGetActivationFactory");
    if (!initialize || !finish || !makeString || !getFactory ||
        FAILED(initialize(RO_INIT_SINGLETHREADED))) return FALSE;
    uninitialize = finish;
    if (FAILED(makeString(name, ARRAYSIZE(name) - 1, &header, &className)) ||
        FAILED(getFactory(className, &IID_ISystemMediaTransportControlsInterop, (void **)&factory))) return FALSE;
    hr = ISystemMediaTransportControlsInterop_GetForWindow(factory, window, &controlsIID, (void **)&controls);
    ISystemMediaTransportControlsInterop_Release(factory);
    if (FAILED(hr)) return FALSE;
    if (FAILED(controls->methods->setPlay(controls, TRUE)) ||
        FAILED(controls->methods->setPause(controls, TRUE)) ||
        FAILED(controls->methods->setNext(controls, TRUE)) ||
        FAILED(controls->methods->setPrevious(controls, TRUE))) return FALSE;
    InterlockedExchangePointer(&handler.window, window);
    subscribed = SUCCEEDED(controls->methods->addButton(controls, &handler, &token));
    return subscribed;
}

void media_controls_update(HWND window, MediaStatus status) {
    if (status == lastStatus || !window) return;
    if (!controls) {
        if (attempted) return;
        attempted = TRUE;
        if (!open_controls(window)) { media_controls_close(); return; }
    }
    if ((lastStatus == MEDIA_CLOSED || status == MEDIA_CLOSED) &&
        FAILED(controls->methods->setEnabled(controls, status != MEDIA_CLOSED))) return;
    if (SUCCEEDED(controls->methods->setStatus(controls, status))) lastStatus = status;
}
