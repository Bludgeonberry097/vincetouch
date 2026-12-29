/* VinceTouch: polled Synaptics RMI4 (F12) over bit-banged I2C on GPIO10/11.
 * Relies on the touch chip being left powered by the UEFI. */
#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>
#include <vhf.h>

#define TLMM_PIN(n)  (0x01000000ULL + 0x1000ULL * (n))
#define PIN_RELEASE  0x1C3   /* func gpio, pull-up, 16 mA, input  */
#define PIN_LOW      0x3C3   /* same with output enabled, value 0 */
#define MAXF 5

typedef struct _CTX {
    volatile ULONG *Pin[2];
    int Sda, Scl;
    UCHAR Addr, Page;
    USHORT DataReg;
    VHFHANDLE Vhf;
    KEVENT Stop;
    PKTHREAD Thread;
    WDFDRIVER Driver;
    UCHAR PrevMask;
} CTX, *PCTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CTX, GetCtx)

#define FINGER \
 0x05,0x0D,0x09,0x22,0xA1,0x02, \
 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02,0x95,0x07,0x81,0x03, \
 0x09,0x51,0x25,0x7F,0x75,0x08,0x95,0x01,0x81,0x02, \
 0x05,0x01,0x55,0x0E,0x65,0x13,0x75,0x10,0x35,0x00, \
 0x09,0x30,0x26,0x37,0x04,0x46,0x0C,0x01,0x81,0x02, \
 0x09,0x31,0x26,0x6F,0x08,0x46,0x18,0x02,0x81,0x02, \
 0x45,0x00,0x55,0x00,0x65,0x00,0xC0

static UCHAR ReportDesc[] = {
 0x05,0x0D,0x09,0x04,0xA1,0x01,0x85,0x01,
 FINGER, FINGER, FINGER, FINGER, FINGER,
 0x05,0x0D,
 0x55,0x0C,0x66,0x01,0x10,0x47,0xFF,0xFF,0x00,0x00,0x27,0xFF,0xFF,0x00,0x00,
 0x75,0x10,0x95,0x01,0x09,0x56,0x81,0x02,
 0x45,0x00,0x55,0x00,0x65,0x00,
 0x09,0x54,0x25,0x7F,0x75,0x08,0x95,0x01,0x81,0x02,
 0x85,0x02,0x09,0x55,0x25,0x05,0xB1,0x02,
 0xC0
};

/* ---------- bit-banged I2C ---------- */
static void Delay(void) { KeStallExecutionProcessor(2); }
static void Line(PCTX c, int pin, int high)
{
    WRITE_REGISTER_ULONG((PULONG)&c->Pin[pin][0], high ? PIN_RELEASE : PIN_LOW);
}
static int Level(PCTX c, int pin) { return READ_REGISTER_ULONG((PULONG)&c->Pin[pin][1]) & 1; }
static BOOLEAN SclHigh(PCTX c)
{
    int i;
    Line(c, c->Scl, 1);
    for (i = 0; i < 2000 && !Level(c, c->Scl); i++) KeStallExecutionProcessor(1);
    Delay();
    return i < 2000;
}
static void Start(PCTX c)
{
    Line(c, c->Sda, 1); SclHigh(c); Line(c, c->Sda, 0); Delay(); Line(c, c->Scl, 0); Delay();
}
static void Stop(PCTX c)
{
    Line(c, c->Sda, 0); Delay(); SclHigh(c); Line(c, c->Sda, 1); Delay();
}
static BOOLEAN SendByte(PCTX c, UCHAR b)
{
    int i, ack;
    for (i = 0; i < 8; i++, b <<= 1) {
        Line(c, c->Sda, (b & 0x80) != 0); Delay();
        if (!SclHigh(c)) return FALSE;
        Line(c, c->Scl, 0);
    }
    Line(c, c->Sda, 1); Delay();
    if (!SclHigh(c)) return FALSE;
    ack = !Level(c, c->Sda);
    Line(c, c->Scl, 0); Delay();
    return (BOOLEAN)ack;
}
static UCHAR RecvByte(PCTX c, BOOLEAN more)
{
    int i; UCHAR b = 0;
    Line(c, c->Sda, 1);
    for (i = 0; i < 8; i++) {
        Delay(); SclHigh(c);
        b = (UCHAR)((b << 1) | Level(c, c->Sda));
        Line(c, c->Scl, 0);
    }
    Line(c, c->Sda, more ? 0 : 1); Delay(); SclHigh(c); Line(c, c->Scl, 0); Delay();
    Line(c, c->Sda, 1);
    return b;
}
static BOOLEAN RegRead(PCTX c, UCHAR reg, UCHAR *buf, int len)
{
    int i; BOOLEAN ok;
    Start(c);
    ok = SendByte(c, (UCHAR)(c->Addr << 1)) && SendByte(c, reg);
    if (ok) { Start(c); ok = SendByte(c, (UCHAR)((c->Addr << 1) | 1)); }
    if (ok) for (i = 0; i < len; i++) buf[i] = RecvByte(c, i + 1 < len);
    Stop(c);
    return ok;
}
static BOOLEAN RegWrite(PCTX c, UCHAR reg, UCHAR val)
{
    BOOLEAN ok;
    Start(c);
    ok = SendByte(c, (UCHAR)(c->Addr << 1)) && SendByte(c, reg) && SendByte(c, val);
    Stop(c);
    return ok;
}

/* ---------- RMI4 ---------- */
static BOOLEAN FindF12(PCTX c)
{
    UCHAR page, e[6], pres[40], size;
    int entry, start;
    for (page = 0; page < 5; page++) {
        if (!RegWrite(c, 0xFF, page)) return FALSE;
        for (entry = 0xE9; entry > 0x10; entry -= 6) {
            if (!RegRead(c, (UCHAR)entry, e, 6)) return FALSE;
            if (e[5] == 0) break;
            if (e[5] != 0x12) continue;
            /* e: query, command, control, data, irq count, function */
            start = 0;
            if (RegRead(c, (UCHAR)(e[0] + 4), &size, 1) && size > 1 && size <= sizeof(pres) &&
                RegRead(c, (UCHAR)(e[0] + 5), pres, size))
                start = pres[pres[0] ? 1 : 3] & 1;   /* skip data0 if present */
            c->Page = page;
            c->DataReg = (USHORT)(e[3] + start);
            return TRUE;
        }
    }
    return FALSE;
}
static void SaveStatus(PCTX c, ULONG status)
{
    WDFKEY key; DECLARE_CONST_UNICODE_STRING(name, L"Status");
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(c->Driver, KEY_SET_VALUE,
                   WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &name, status);
        WdfRegistryClose(key);
    }
}
static BOOLEAN Probe(PCTX c)
{
    static const UCHAR addr[] = { 0x20, 0x70 };
    int a, swap, i;
    for (swap = 0; swap < 2; swap++) {
        c->Sda = swap; c->Scl = !swap;
        Line(c, c->Sda, 1); Line(c, c->Scl, 1);
        for (i = 0; i < 9; i++) { Line(c, c->Scl, 0); Delay(); SclHigh(c); }
        Stop(c);
        for (a = 0; a < 2; a++) {
            c->Addr = addr[a];
            if (FindF12(c)) {
                /* 0x0001aaSd: found, aa = address, S = pins swapped */
                SaveStatus(c, 0x10000 | ((ULONG)c->Addr << 8) | (swap << 4) | 1);
                RegWrite(c, 0xFF, c->Page);
                return TRUE;
            }
        }
    }
    SaveStatus(c, 0xE0000001);   /* no chip with F12 answered */
    return FALSE;
}

static void Report(PCTX c, const UCHAR *d)
{
    UCHAR r[34]; HID_XFER_PACKET p;
    int i, n = 0; UCHAR mask = 0, *f;
    USHORT scan;
    RtlZeroMemory(r, sizeof(r));
    r[0] = 1;
    for (i = 0; i < MAXF; i++) {
        const UCHAR *o = d + i * 8;
        BOOLEAN down = o[0] != 0 && o[0] != 0xFF;
        ULONG x = o[1] | (o[2] << 8), y = o[3] | (o[4] << 8);
        if (down) mask |= (UCHAR)(1 << i);
        if (!down && !(c->PrevMask & (1 << i))) continue;
        f = r + 1 + 6 * n++;
        if (x > 1079) x = 1079;
        if (y > 2159) y = 2159;
        f[0] = down; f[1] = (UCHAR)i;
        f[2] = (UCHAR)x; f[3] = (UCHAR)(x >> 8);
        f[4] = (UCHAR)y; f[5] = (UCHAR)(y >> 8);
    }
    c->PrevMask = mask;
    if (!n) return;
    scan = (USHORT)(KeQueryInterruptTime() / 1000);   /* 100 us units */
    r[31] = (UCHAR)scan; r[32] = (UCHAR)(scan >> 8); r[33] = (UCHAR)n;
    p.reportBuffer = r; p.reportBufferLen = sizeof(r); p.reportId = 1;
    VhfReadReportSubmit(c->Vhf, &p);
}

static void Wait(PCTX c, int ms)
{
    LARGE_INTEGER t; t.QuadPart = -10000LL * ms;
    KeWaitForSingleObject(&c->Stop, Executive, KernelMode, FALSE, &t);
}
static KSTART_ROUTINE Poll;
static void Poll(PVOID arg)
{
    PCTX c = (PCTX)arg; UCHAR d[MAXF * 8]; BOOLEAN ready = FALSE; int errors = 0;
    while (!KeReadStateEvent(&c->Stop)) {
        if (!ready) {
            ready = Probe(c);
            if (!ready) { Wait(c, 2000); continue; }
        }
        if (RegRead(c, (UCHAR)c->DataReg, d, sizeof(d))) { errors = 0; Report(c, d); }
        else if (++errors > 50) { ready = FALSE; errors = 0; }
        Wait(c, 12);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---------- WDF / VHF ---------- */
static void GetFeature(PVOID context, VHFOPERATIONHANDLE op, PVOID opctx, PHID_XFER_PACKET p)
{
    PCTX c = (PCTX)context; NTSTATUS s = STATUS_INVALID_PARAMETER;
    UNREFERENCED_PARAMETER(opctx);
    if (p->reportId == 2 && p->reportBufferLen >= 2) {
        p->reportBuffer[0] = 2; p->reportBuffer[1] = MAXF; s = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(op, s);
    UNREFERENCED_PARAMETER(c);
}
static NTSTATUS D0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PCTX c = GetCtx(dev); HANDLE h; NTSTATUS s;
    UNREFERENCED_PARAMETER(prev);
    KeClearEvent(&c->Stop);
    s = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, Poll, c);
    if (!NT_SUCCESS(s)) return s;
    ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID*)&c->Thread, NULL);
    ZwClose(h);
    return STATUS_SUCCESS;
}
static NTSTATUS D0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE next)
{
    PCTX c = GetCtx(dev);
    UNREFERENCED_PARAMETER(next);
    KeSetEvent(&c->Stop, 0, FALSE);
    if (c->Thread) {
        KeWaitForSingleObject(c->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(c->Thread);
        c->Thread = NULL;
    }
    return STATUS_SUCCESS;
}
static void Cleanup(WDFOBJECT obj)
{
    PCTX c = GetCtx((WDFDEVICE)obj); int i;
    if (c->Vhf) VhfDelete(c->Vhf, TRUE);
    for (i = 0; i < 2; i++) if (c->Pin[i]) MmUnmapIoSpace((PVOID)c->Pin[i], 0x1000);
}
static NTSTATUS DeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp; WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE dev; PCTX c; VHF_CONFIG cfg; NTSTATUS s; int i;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = D0Entry;
    pnp.EvtDeviceD0Exit = D0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, CTX);
    attr.EvtCleanupCallback = Cleanup;
    s = WdfDeviceCreate(&init, &attr, &dev);
    if (!NT_SUCCESS(s)) return s;
    c = GetCtx(dev);
    c->Driver = drv;
    KeInitializeEvent(&c->Stop, NotificationEvent, FALSE);
    for (i = 0; i < 2; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = TLMM_PIN(10 + i);
        c->Pin[i] = (volatile ULONG*)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        if (!c->Pin[i]) return STATUS_INSUFFICIENT_RESOURCES;
        WRITE_REGISTER_ULONG((PULONG)&c->Pin[i][1], 0);
    }
    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(dev), sizeof(ReportDesc), ReportDesc);
    cfg.VhfClientContext = c;
    cfg.EvtVhfAsyncOperationGetFeature = GetFeature;
    s = VhfCreate(&cfg, &c->Vhf);
    if (!NT_SUCCESS(s)) return s;
    return VhfStart(c->Vhf);
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT obj, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, DeviceAdd);
    return WdfDriverCreate(obj, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
