// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU / SM8850P) macOS 27.3 (26C5035r) IOHIDDevice Runtime-Adopted Bridge.
//
// Publishes 3 clean IOHIDDevice services sharing one PAC-verified adopted vtable:
//   1. BaldurTouchHid   (10-finger Touch Screen, 19040x30400 portrait, Built-In + DisplayIntegrated)
//   2. BaldurPenHid     (Lenovo Tab Pen Plus AP500U, 4096-level pressure + tilt + barrel buttons)
//   3. BaldurButtonsHid (Power, Volume Up, Volume Down Consumer Control)
//
// Uses runtime live-vtable adoption against prelinked IOHIDFamily (exact same XnuPrelink-safe
// arm64e PAC pattern proven in BaldurEthernet.cpp and GopDisplayStart.cpp), requiring zero
// external IOHIDFamily headers and zero fixed-VA .S bindings.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "BaldurHidSlots.h"
#include "BaldurNt36536.h"
#include "BaldurTouch.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

/* Verified 26C5035r IOHIDDevice vtable slots & PAC diversities (hid-device-26C5035r.json). */
constexpr unsigned kSlotGetMetaClass     = 7;   /* 0xfffc */
constexpr unsigned kSlotFree             = 22;  /* 0xedc5 */
constexpr unsigned kSlotInitDict         = 77;  /* 0x43aa */
constexpr unsigned kSlotStart            = 190; /* 0x3c68 */
constexpr unsigned kSlotStop             = 191; /* 0xb085 */
constexpr unsigned kSlotHandleOpen       = 195; /* 0x55eb */
constexpr unsigned kSlotNewTransport     = 275; /* 0x6be3 */
constexpr unsigned kSlotNewProduct       = 277; /* 0x4f55 */
constexpr unsigned kSlotNewVendorID      = 278; /* 0x4897 */
constexpr unsigned kSlotNewProductID     = 279; /* 0x01c8 */
constexpr unsigned kSlotNewPrimaryUsage  = 282; /* 0x3fbc */
constexpr unsigned kSlotNewPrimaryPage   = 283; /* 0x4e1a */
constexpr unsigned kSlotNewReportDesc    = 284; /* 0x3f76 (pure virtual) */
constexpr unsigned kSlotHandleReport     = 285; /* 0xd548 */
constexpr unsigned kSlotNewLocationID    = 296; /* 0x54cf */
constexpr unsigned kSlotHandleReportTime = 301; /* 0xfc7f */

enum HidRole : uint8_t {
    kRoleTouch   = 0,
    kRolePen     = 1,
    kRoleButtons = 2,
};

/* --- Compact USB HID Report Descriptors --- */

/* 10-finger Touch Screen (Report ID 1, 64 bytes: 1 + 10*6 + 1 + 2), 19040 x 30400 (0x4A5F x 0x76BF). */
#define TOUCH_FINGER_DESC                                                        \
    0x09, 0x22,                   /* Usage (Finger) */                           \
    0xA1, 0x02,                   /* Collection (Logical) */                     \
      0x09, 0x42,                 /*   Usage (Tip Switch) */                     \
      0x09, 0x32,                 /*   Usage (In Range) */                       \
      0x09, 0x47,                 /*   Usage (Confidence) */                     \
      0x15, 0x00, 0x25, 0x01,     /*   Logical Min 0, Max 1 */                   \
      0x75, 0x01, 0x95, 0x03,     /*   Report Size 1, Count 3 */                 \
      0x81, 0x02,                 /*   Input (Data,Var,Abs) */                   \
      0x75, 0x05, 0x95, 0x01,     /*   5-bit pad */                              \
      0x81, 0x03,                 /*   Input (Const) */                          \
      0x09, 0x51,                 /*   Usage (Contact Identifier) */             \
      0x15, 0x00, 0x25, 0x7F,     /*   Logical Min 0, Max 127 */                 \
      0x75, 0x08, 0x95, 0x01,     /*   Report Size 8, Count 1 */                 \
      0x81, 0x02,                 /*   Input (Data,Var,Abs) */                   \
      0x05, 0x01,                 /*   Usage Page (Generic Desktop) */           \
      0x09, 0x30,                 /*   Usage (X) */                              \
      0x15, 0x00, 0x26, 0x5F, 0x4A, /* Logical Max 19039 */                      \
      0x35, 0x00, 0x46, 0x78, 0x00, /* Physical Max 120 mm */                    \
      0x55, 0x0D, 0x65, 0x11,     /*   Unit Exp -3, cm */                        \
      0x75, 0x10, 0x95, 0x01,     /*   16-bit */                                 \
      0x81, 0x02,                 /*   Input (Data,Var,Abs) */                   \
      0x09, 0x31,                 /*   Usage (Y) */                              \
      0x15, 0x00, 0x26, 0xBF, 0x76, /* Logical Max 30399 */                      \
      0x35, 0x00, 0x46, 0xBE, 0x00, /* Physical Max 190 mm */                    \
      0x75, 0x10, 0x95, 0x01,     /*   16-bit */                                 \
      0x81, 0x02,                 /*   Input (Data,Var,Abs) */                   \
      0x05, 0x0D,                 /*   Usage Page (Digitizer) */                 \
    0xC0                          /* End Collection */

static const uint8_t kTouchReportDesc[] = {
    0x05, 0x0D,                   /* Usage Page (Digitizer) */
    0x09, 0x04,                   /* Usage (Touch Screen) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, 0x01,                 /*   Report ID (1) */
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      TOUCH_FINGER_DESC,
      0x09, 0x54,                 /*   Usage (Contact Count) */
      0x15, 0x00, 0x25, 0x0A,     /*   Logical Min 0, Max 10 */
      0x75, 0x08, 0x95, 0x01,
      0x81, 0x02,
      0x09, 0x56,                 /*   Usage (Scan Time) */
      0x15, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00,
      0x75, 0x10, 0x95, 0x01,
      0x81, 0x02,
    0xC0
};

/* Integrated Pen / Stylus (Report ID 1, 12 bytes: flags, X, Y, Pressure 0..4095, TiltX/Y, Dist). */
static const uint8_t kPenReportDesc[] = {
    0x05, 0x0D,                   /* Usage Page (Digitizer) */
    0x09, 0x02,                   /* Usage (Pen) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, 0x01,                 /*   Report ID (1) */
      0x09, 0x20,                 /*   Usage (Stylus) */
      0xA1, 0x00,                 /*   Collection (Physical) */
        0x09, 0x42,               /*     Tip Switch */
        0x09, 0x44,               /*     Barrel Switch */
        0x09, 0x5A,               /*     Secondary Barrel Switch */
        0x09, 0x32,               /*     In Range */
        0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x04,
        0x81, 0x02,
        0x75, 0x04, 0x95, 0x01,   /*     4-bit pad */
        0x81, 0x03,
        0x05, 0x01,               /*     Usage Page (Generic Desktop) */
        0x09, 0x30,               /*     X */
        0x15, 0x00, 0x26, 0x5F, 0x4A,
        0x75, 0x10, 0x95, 0x01,
        0x81, 0x02,
        0x09, 0x31,               /*     Y */
        0x15, 0x00, 0x26, 0xBF, 0x76,
        0x75, 0x10, 0x95, 0x01,
        0x81, 0x02,
        0x05, 0x0D,               /*     Usage Page (Digitizer) */
        0x09, 0x30,               /*     Tip Pressure (0..4095) */
        0x15, 0x00, 0x26, 0xFF, 0x0F,
        0x75, 0x10, 0x95, 0x01,
        0x81, 0x02,
        0x09, 0x3D,               /*     X Tilt (-60..60) */
        0x09, 0x3E,               /*     Y Tilt (-60..60) */
        0x15, 0xC4, 0x25, 0x3C,
        0x75, 0x08, 0x95, 0x02,
        0x81, 0x02,
        0x09, 0x3B,               /*     Transducer Index / Hover Distance */
        0x15, 0x00, 0x25, 0x01,
        0x75, 0x10, 0x95, 0x01,
        0x81, 0x02,
      0xC0,
    0xC0
};

/* Consumer Buttons (Report ID 2, 2 bytes: Menu, Power, Vol+, Vol-). */
static const uint8_t kButtonsReportDesc[] = {
    0x05, 0x0C,                   /* Usage Page (Consumer) */
    0x09, 0x01,                   /* Usage (Consumer Control) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, 0x02,                 /*   Report ID (2) */
      0x09, 0x40,                 /*   Menu */
      0x09, 0x30,                 /*   Power */
      0x09, 0xE9,                 /*   Volume Increment */
      0x09, 0xEA,                 /*   Volume Decrement */
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x04,
      0x81, 0x02,
      0x75, 0x04, 0x95, 0x01,
      0x81, 0x03,
    0xC0
};

static constexpr unsigned kBufRingSize = 4u;

struct BaldurHidObj {
    uint8_t familyStorage[BALDUR_HID_INSTANCE_SIZE];
    HidRole role;
    uint8_t pad[3];
    uint32_t ringIdx;
    IOBufferMemoryDescriptor *bufs[kBufRingSize];
};

static_assert(offsetof(BaldurHidObj, role) == BALDUR_HID_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOHIDDevice instance size");

class BaldurHidMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    BaldurHidMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(BaldurHidMetaClass) unsigned char gHidMetaStorage[sizeof(BaldurHidMetaClass)];
const OSMetaClass *gHidMeta;
const volatile uint64_t *gLiveHidVtable;
uint64_t gAdoptedHidVtable[BALDUR_HID_SLOT_COUNT];
uintptr_t gHidC2Addr;
uint32_t gHidInited;

BaldurHidObj *gTouchDev;
BaldurHidObj *gPenDev;
BaldurHidObj *gBtnDev;
volatile uint64_t gLastActivityMs;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn hidSlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveHidVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = baldur_hid_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

void installHidOverride(unsigned slot, void *fn)
{
    uint16_t div = baldur_hid_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[slot], div));
    gAdoptedHidVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

const OSMetaClass *hid_getMetaClass(const void *) { return gHidMeta; }

bool hid_init(void *self, OSDictionary *dict)
{
    typedef bool (*InitFn)(void *, OSDictionary *);
    if (!hidSlot<InitFn>(kSlotInitDict)(self, dict)) {
        return false;
    }
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    svc->setProperty("Built-In", kOSBooleanTrue);
    svc->setProperty("HIDDefaultBehavior", "");
    if (obj->role == kRoleTouch) {
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        svc->setProperty("PrimaryUsagePage", 0x0DULL, 32);
        svc->setProperty("PrimaryUsage", 0x04ULL, 32);
        svc->setProperty("VendorID", 0x0603ULL, 32);   /* Novatek */
        svc->setProperty("ProductID", 0x6536ULL, 32);  /* NT36536 */
        svc->setProperty("LocationID", 0x01A80000ULL, 32);
        svc->setProperty("ReportInterval", 6060ULL, 32); /* 165 Hz */
    } else if (obj->role == kRolePen) {
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("PrimaryUsagePage", 0x0DULL, 32);
        svc->setProperty("PrimaryUsage", 0x02ULL, 32);
        svc->setProperty("VendorID", 0x0603ULL, 32);
        svc->setProperty("ProductID", 0x6537ULL, 32);  /* NT36536 Pen */
        svc->setProperty("LocationID", 0x01A80001ULL, 32);
    } else {
        svc->setProperty("PrimaryUsagePage", 0x0CULL, 32);
        svc->setProperty("PrimaryUsage", 0x01ULL, 32);
        svc->setProperty("VendorID", 0x17EFULL, 32);   /* Lenovo */
        svc->setProperty("ProductID", 0x323FULL, 32);  /* TB323FU Buttons */
        svc->setProperty("LocationID", 0x01A80002ULL, 32);
    }
    return true;
}

bool hid_start(void *self, IOService *provider)
{
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    size_t cap = (obj->role == kRoleTouch) ? BALDUR_HID_TOUCH_RPT_LEN
               : (obj->role == kRolePen)   ? BALDUR_HID_PEN_RPT_LEN
                                           : BALDUR_HID_BTN_RPT_LEN;
    for (unsigned i = 0; i < kBufRingSize; i++) {
        obj->bufs[i] = IOBufferMemoryDescriptor::withCapacity(cap, kIODirectionOutIn, false);
        if (!obj->bufs[i]) {
            return false;
        }
        obj->bufs[i]->setLength(cap);
    }
    typedef bool (*StartFn)(void *, IOService *);
    return hidSlot<StartFn>(kSlotStart)(self, provider);
}

void hid_stop(void *self, IOService *provider)
{
    typedef void (*StopFn)(void *, IOService *);
    hidSlot<StopFn>(kSlotStop)(self, provider);
}

void hid_free(void *self)
{
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    for (unsigned i = 0; i < kBufRingSize; i++) {
        OSSafeReleaseNULL(obj->bufs[i]);
    }
    typedef void (*FreeFn)(void *);
    hidSlot<FreeFn>(kSlotFree)(self);
}

bool hid_handleOpen(void *self, IOService *client, IOOptionBits options, void *arg)
{
    typedef bool (*OpenFn)(void *, IOService *, IOOptionBits, void *);
    return hidSlot<OpenFn>(kSlotHandleOpen)(self, client, options, arg);
}

OSString *hid_newTransportString(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSString::withCString(obj->role == kRoleButtons ? "Virtual" : "SPI");
}

OSString *hid_newProductString(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    if (obj->role == kRoleTouch) return OSString::withCString("Lenovo Legion Y700 NT36536 Touch");
    if (obj->role == kRolePen)   return OSString::withCString("Lenovo Tab Pen Plus (NT36536)");
    return OSString::withCString("Lenovo Legion Y700 Hardware Buttons");
}

OSNumber *hid_newVendorID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSNumber::withNumber(obj->role == kRoleButtons ? 0x17EFULL : 0x0603ULL, 32);
}

OSNumber *hid_newProductID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    uint32_t pid = (obj->role == kRoleTouch) ? 0x6536u
                 : (obj->role == kRolePen)   ? 0x6537u
                                             : 0x323Fu;
    return OSNumber::withNumber((uint64_t)pid, 32);
}

OSNumber *hid_newPrimaryUsagePage(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSNumber::withNumber(obj->role == kRoleButtons ? 0x0CULL : 0x0DULL, 32);
}

OSNumber *hid_newPrimaryUsage(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    uint32_t u = (obj->role == kRoleTouch) ? 0x04u
               : (obj->role == kRolePen)   ? 0x02u
                                           : 0x01u;
    return OSNumber::withNumber((uint64_t)u, 32);
}

OSNumber *hid_newLocationID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSNumber::withNumber(0x01A80000ULL + (uint64_t)obj->role, 32);
}

IOReturn hid_newReportDescriptor(const void *self, IOMemoryDescriptor **outDesc)
{
    if (!outDesc) return kIOReturnBadArgument;
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    const uint8_t *bytes = nullptr;
    size_t len = 0;
    if (obj->role == kRoleTouch) {
        bytes = kTouchReportDesc; len = sizeof(kTouchReportDesc);
    } else if (obj->role == kRolePen) {
        bytes = kPenReportDesc; len = sizeof(kPenReportDesc);
    } else {
        bytes = kButtonsReportDesc; len = sizeof(kButtonsReportDesc);
    }
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionOutIn);
    if (!md) return kIOReturnNoMemory;
    *outDesc = md;
    return kIOReturnSuccess;
}

BaldurHidObj *spawnHidDevice(HidRole role, const char *name, IOService *provider)
{
    BaldurHidObj *obj = (BaldurHidObj *)OSObject::operator new(sizeof(BaldurHidObj));
    if (!obj) return nullptr;
    memset(obj, 0, sizeof(BaldurHidObj));
    obj->role = role;

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)gHidC2Addr, ptrauth_key_function_pointer, 0));
    c2(obj, gHidMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedHidVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setName(name);
    if (!svc->attach(provider)) {
        svc->release();
        return nullptr;
    }
    if (!svc->start(provider)) {
        svc->detach(provider);
        svc->release();
        return nullptr;
    }
    svc->registerService();
    return obj;
}

int dispatchReport(BaldurHidObj *dev, const uint8_t *report, size_t len, uint64_t tsAbs)
{
    if (!dev || !gLiveHidVtable) return -19;
    uint32_t idx = __atomic_fetch_add(&dev->ringIdx, 1u, __ATOMIC_RELAXED) % kBufRingSize;
    IOBufferMemoryDescriptor *md = dev->bufs[idx];
    if (!md || !md->getBytesNoCopy()) return -12;
    memcpy(md->getBytesNoCopy(), report, len);
    md->setLength(len);
    if (tsAbs != 0ULL) {
        typedef IOReturn (*RptTimeFn)(void *, uint64_t, IOMemoryDescriptor *, uint32_t, IOOptionBits);
        IOReturn rc = hidSlot<RptTimeFn>(kSlotHandleReportTime)(dev, tsAbs, md, 0u, 0u);
        return (rc == kIOReturnSuccess) ? 0 : (int)rc;
    }
    typedef IOReturn (*RptFn)(void *, IOMemoryDescriptor *, uint32_t, IOOptionBits);
    IOReturn rc = hidSlot<RptFn>(kSlotHandleReport)(dev, md, 0u, 0u);
    return (rc == kIOReturnSuccess) ? 0 : (int)rc;
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

} /* namespace */

extern "C" {

int baldur_hid_init(void)
{
    if (__atomic_load_n(&gHidInited, __ATOMIC_ACQUIRE)) {
        return 0;
    }

    const OSMetaClass *ioHidMeta = findMetaClass("IOHIDDevice");
    if (!ioHidMeta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
        ioHidMeta = findMetaClass("IOHIDDevice");
    }
    if (!ioHidMeta || ioHidMeta->getClassSize() != BALDUR_HID_INSTANCE_SIZE) {
        printf("BALDUR HID: IOHIDDevice meta=%p size=0x%x expected=0x%x\n",
               (const void *)ioHidMeta,
               ioHidMeta ? ioHidMeta->getClassSize() : 0u,
               (unsigned)BALDUR_HID_INSTANCE_SIZE);
        return -19;
    }

    uintptr_t slide = (uintptr_t)ioHidMeta - BALDUR_HID_METACLASS_VA;
    if ((slide & 0x3FFFull) != 0) {
        printf("BALDUR HID: unaligned slide %llx\n", (unsigned long long)slide);
        return -22;
    }
    uintptr_t liveVtableAddr = BALDUR_HID_VTABLE_VA + slide;
    uintptr_t c2Addr = BALDUR_HID_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || !canonicalKernelVa(c2Addr)) {
        return -14;
    }
    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue != 0xd503245fu) {
        printf("BALDUR HID: C2 prologue %08x != bti c\n", c2Prologue);
        return -22;
    }

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < BALDUR_HID_SLOT_COUNT; s++) {
        uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveVtable[s],
                                                      ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("BALDUR HID: invalid live vtable slot %u\n", s);
            return -22;
        }
    }
    gLiveHidVtable = liveVtable;
    gHidC2Addr = c2Addr;

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    BaldurHidMetaClass *metaObj = new (gHidMetaStorage) BaldurHidMetaClass(
        "BaldurHidDevice", ioHidMeta, (unsigned int)sizeof(BaldurHidObj));
    (void)OSMetaClass::postModLoad(modHandle);
    gHidMeta = metaObj;

    for (unsigned s = 0; s < BALDUR_HID_SLOT_COUNT; s++) {
        uint16_t div = baldur_hid_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[s], div));
        gAdoptedHidVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installHidOverride(kSlotGetMetaClass,    (void *)&hid_getMetaClass);
    installHidOverride(kSlotFree,            (void *)&hid_free);
    installHidOverride(kSlotInitDict,        (void *)&hid_init);
    installHidOverride(kSlotStart,           (void *)&hid_start);
    installHidOverride(kSlotStop,            (void *)&hid_stop);
    installHidOverride(kSlotHandleOpen,      (void *)&hid_handleOpen);
    installHidOverride(kSlotNewTransport,    (void *)&hid_newTransportString);
    installHidOverride(kSlotNewProduct,      (void *)&hid_newProductString);
    installHidOverride(kSlotNewVendorID,     (void *)&hid_newVendorID);
    installHidOverride(kSlotNewProductID,    (void *)&hid_newProductID);
    installHidOverride(kSlotNewPrimaryUsage, (void *)&hid_newPrimaryUsage);
    installHidOverride(kSlotNewPrimaryPage,  (void *)&hid_newPrimaryUsagePage);
    installHidOverride(kSlotNewReportDesc,   (void *)&hid_newReportDescriptor);
    installHidOverride(kSlotNewLocationID,   (void *)&hid_newLocationID);

    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *provider = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    if (match) match->release();
    if (!provider) {
        provider = IOService::getResourceService();
        if (provider) provider->retain();
    }
    if (!provider) {
        printf("BALDUR HID: no provider\n");
        return -19;
    }

    gTouchDev = spawnHidDevice(kRoleTouch,   "BaldurTouchHid",   provider);
    gPenDev   = spawnHidDevice(kRolePen,     "BaldurPenHid",     provider);
    gBtnDev   = spawnHidDevice(kRoleButtons, "BaldurButtonsHid", provider);
    provider->release();

    __atomic_store_n(&gHidInited, 1u, __ATOMIC_RELEASE);
    printf("BALDUR HID: registered touch=%p pen=%p buttons=%p\n",
           (void *)gTouchDev, (void *)gPenDev, (void *)gBtnDev);
    return (gTouchDev && gBtnDev) ? 0 : -12;
}

void baldur_hid_tickle_user_activity(const char *reason)
{
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    uint64_t ms = (ns / 1000000ULL) | 1ULL;
    uint64_t prev = __atomic_load_n(&gLastActivityMs, __ATOMIC_ACQUIRE);
    if (prev && ms >= prev && (ms - prev) < 3000ULL) {
        return;
    }
    if (!__atomic_compare_exchange_n(&gLastActivityMs, &prev, ms, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        IOService *src = gTouchDev ? reinterpret_cast<IOService *>(gTouchDev)
                                   : static_cast<IOService *>(root);
        root->requestUserActive(src, reason ? reason : "baldur hid");
    }
#else
    (void)reason;
#endif
}

int baldur_hid_publish_touch(const struct baldur_touch_frame *frame, uint16_t scan_time, uint64_t ts_abs)
{
    if (!gTouchDev || !frame) return -19;
    uint8_t rpt[BALDUR_HID_TOUCH_RPT_LEN];
    baldur_nvt_encode_touch_hid(frame, scan_time, rpt);
    int rc = dispatchReport(gTouchDev, rpt, sizeof(rpt), ts_abs);
    if (rc == 0 && frame->count > 0u) {
        baldur_hid_tickle_user_activity("baldur touch");
    }
    return rc;
}

int baldur_hid_publish_pen(const struct baldur_pen_state *pen, uint64_t ts_abs)
{
    if (!gPenDev || !pen) return -19;
    uint8_t rpt[BALDUR_HID_PEN_RPT_LEN];
    baldur_nvt_encode_pen_hid(pen, rpt);
    int rc = dispatchReport(gPenDev, rpt, sizeof(rpt), ts_abs);
    if (rc == 0 && pen->present) {
        baldur_hid_tickle_user_activity("baldur pen");
    }
    return rc;
}

int baldur_hid_publish_buttons(uint32_t mask)
{
    if (!gBtnDev) return -19;
    uint8_t rpt[BALDUR_HID_BTN_RPT_LEN];
    rpt[0] = 2u;
    rpt[1] = (uint8_t)(mask & 0x0Fu);
    int rc = dispatchReport(gBtnDev, rpt, sizeof(rpt), 0ULL);
    if (rc == 0 && mask != 0u) {
        baldur_hid_tickle_user_activity("baldur button");
    }
    return rc;
}

void baldur_hid_notify_lid(bool closed)
{
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        root->setProperty("AppleClamshellState", closed ? kOSBooleanTrue : kOSBooleanFalse);
        if (!closed) {
            root->requestUserActive(root, "baldur lid open");
        }
    }
#else
    (void)closed;
#endif
}

} /* extern "C" */
