// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR macOS 27.3 en0 Wi-Fi 7 Network Controller & Interface
// (Runtime-Adopted IOEthernetController + IOEthernetInterface + BaldurWifiUserClient).
//
// Brings up en0 immediately at boot (satisfying IOTimeSyncFamily / clocksyncd / WindowServer),
// advertises IOClassNameOverride="IO80211Controller" + IFNET_SUBFAMILY_WIFI + IEEE 802.11 medium
// so macOS airportd / System Settings recognize en0 as native Wi-Fi, and seamlessly binds TX,
// link state, link speed, BSD ifnet, Apple80211 ioctls, and IOUserClient requests to the
// WCN7860 Peach v2 Ath12kWifi runtime once baldur_ethernet_wifi_attach() is called.
//
// Zero IONetworkingFamily link symbols and zero external SDK headers (100% XnuPrelink-safe).

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>

#include "BaldurEthernetSlots.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

/* Verified 26C5035r IOEthernetController vtable slots & PAC diversities. */
constexpr unsigned kSlotGetMetaClass        = 7;   /* 0xfffc */
constexpr unsigned kSlotStart               = 190; /* 0x3c68 */
constexpr unsigned kSlotStop                = 191; /* 0xb085 */
constexpr unsigned kSlotOutputPacket        = 273; /* 0x9848 */
constexpr unsigned kSlotGetFeatures         = 274; /* 0xe6e8 */
constexpr unsigned kSlotGetMediumDict       = 279; /* 0x004a */
constexpr unsigned kSlotFreePacket          = 303; /* 0xa2d8 */
constexpr unsigned kSlotPublishMediumDict   = 308; /* 0xbe65 */
constexpr unsigned kSlotSetSelectedMedium   = 309; /* 0x70a1 */
constexpr unsigned kSlotSetLinkStatus       = 310; /* 0x6eee */
constexpr unsigned kSlotEnable              = 316; /* 0x6f6f */
constexpr unsigned kSlotDisable             = 317; /* 0x1804 */
constexpr unsigned kSlotAttachInterface     = 318; /* 0x5f28 */
constexpr unsigned kSlotDetachInterface     = 319; /* 0xac19 */
constexpr unsigned kSlotCreateInterface     = 320; /* 0x86d4 */
constexpr unsigned kSlotGetHwAddress        = 362; /* 0xe6df (pure virtual) */
constexpr unsigned kSlotSetMulticastMode    = 364; /* 0xc8ed */
constexpr unsigned kSlotSetMulticastList    = 365; /* 0xc02e */
constexpr unsigned kSlotSetPromiscMode      = 366; /* 0x7a53 */

/* Verified 26C5035r IOEthernetInterface vtable slots & PAC diversities. */
constexpr unsigned kIfSlotGetMetaClass      = 7;   /* 0xfffc */
constexpr unsigned kIfSlotNewUserClient     = 245; /* 0x808e */
constexpr unsigned kIfSlotInitWithCtrl      = 273; /* 0x6a1c */
constexpr unsigned kIfSlotGetNamePrefix     = 282; /* 0x28c9 */
constexpr unsigned kIfSlotGetUnitNumber     = 289; /* 0xf2e7 */
constexpr unsigned kIfSlotPerformCommand    = 306; /* 0xc036 */
constexpr unsigned kIfSlotGetIfnet          = 307; /* 0x433c */
constexpr unsigned kIfSlotAttachToDataLink  = 314; /* 0x0397 */

constexpr uint32_t kIONetworkFeatureNoBSDWait = 0x00000001u;
constexpr uint32_t kIONetworkLinkValid        = 0x00000001u;
constexpr uint32_t kIONetworkLinkActive       = 0x00000002u;
constexpr uint32_t kIOMediumIEEE80211Auto     = 0x00000080u;
constexpr unsigned long kSiocSA80211          = 0x802869c8UL;
constexpr unsigned long kSiocGA80211          = 0xc02869c9UL;

static int (*volatile gWifiOutput)(mbuf_t) = nullptr;
static int (*volatile gWifiRequest)(unsigned long, void *) = nullptr;
static int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
static volatile bool gWifiLink = false;

class BaldurWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(BaldurWifiUserClient)
    enum { kInputSize = 0x3c30, kRequestAt = 0x3c08, kDataAt = 8, kDataMax = 0x3c00 };
    bool administrator = false;
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
        administrator = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }
    IOReturn clientClose() override {
        terminate();
        return kIOReturnSuccess;
    }
    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value) {
        if (!args->structureOutput || args->structureOutputSize < 1) return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    IOReturn handleRequest(IOExternalMethodArguments *args) {
        int (*handler)(unsigned long, void *, void *, uint32_t) = gWifiKernelRequest;
        if (!handler) return ENXIO;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(kInputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            if (in->getLength() == kInputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, kInputSize) == kInputSize;
                in->complete();
            }
        } else if (args->structureInput && args->structureInputSize == kInputSize) {
            memcpy(input, args->structureInput, kInputSize);
            have = true;
        }
        if (have) {
            uint32_t code = 0, sent = 0, length = 0;
            memcpy(&code, input, 4);
            memcpy(&sent, input + 4, 4);
            memcpy(&length, input + kRequestAt + 24, 4);
            const bool set = (code == kSiocSA80211);
            const uint32_t room = args->structureOutputDescriptor
                                  ? args->structureOutputDescriptorSize
                                  : args->structureOutputSize;
            if (!length) {
                if (set) length = sent;
                else if (sent) length = sent < room ? sent : room;
                else if (room > 4) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);
                memcpy(input + kRequestAt + 24, &length, 4);
            }
            if ((set || code == kSiocGA80211) && length <= kDataMax && sent <= kDataMax) {
                if (set && !administrator) {
                    result = kIOReturnNotPrivileged;
                } else {
                    if (sent < length) memset(input + kDataAt + sent, 0, length - sent);
                    result = static_cast<IOReturn>(handler(code, input + kRequestAt, input + kDataAt, length));
                    if (!result && !set) {
                        uint32_t value = 0;
                        memcpy(&value, input + kRequestAt + 20, 4);
                        memcpy(&length, input + kRequestAt + 24, 4);
                        if (length > kDataMax) length = kDataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize ? bytes : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) result = kIOReturnVMError;
                            else {
                                if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                                else args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize ? bytes : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n);
                            args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        IOFreeData(input, kInputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case 0: return handleRequest(args);
        case 1: return answerByte(args, 1);
        case 5: return answerByte(args, 0);
        case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(BaldurWifiUserClient, IOUserClient)

struct BaldurEthIfaceObj {
    uint8_t familyStorage[BALDUR_ETH_IFACE_INSTANCE_SIZE];
    uint32_t flags;
};

static_assert(offsetof(BaldurEthIfaceObj, flags) == BALDUR_ETH_IFACE_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOEthernetInterface instance size");

struct BaldurEthObj {
    uint8_t familyStorage[BALDUR_ETH_INSTANCE_SIZE];
    IOService *iface;
    const void *medium;
    uint64_t linkSpeedBps;
    uint8_t mac[6];
    bool enabled;
    uint8_t pad;
};

static_assert(offsetof(BaldurEthObj, iface) == BALDUR_ETH_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOEthernetController instance size");

class BaldurAdoptedMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    BaldurAdoptedMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(BaldurAdoptedMetaClass) unsigned char gEthMetaStorage[sizeof(BaldurAdoptedMetaClass)];
alignas(BaldurAdoptedMetaClass) unsigned char gIfaceMetaStorage[sizeof(BaldurAdoptedMetaClass)];
const OSMetaClass *gEthMeta;
const OSMetaClass *gIfaceMeta;
const volatile uint64_t *gLiveFamilyVtable;
const volatile uint64_t *gLiveIfaceVtable;
uint64_t gAdoptedVtable[BALDUR_ETH_SLOT_COUNT];
uint64_t gAdoptedIfaceVtable[BALDUR_ETH_IFACE_SLOT_COUNT];
uintptr_t gEthSlide;
uintptr_t gIfaceC2Addr;
bool gIfaceAdopted;
BaldurEthObj *volatile gActiveController;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn familySlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveFamilyVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = baldur_eth_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn ifaceSlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveIfaceVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = baldur_eth_iface_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn resolvedKextFn(uint64_t fixtureVa)
{
    uintptr_t addr = (uintptr_t)fixtureVa + gEthSlide;
    if (!canonicalKernelVa(addr) || (addr & 3u) != 0) return nullptr;
    uint32_t insn = 0;
    memcpy(&insn, (const void *)addr, sizeof(insn));
    if (insn != 0xd503245fu) return nullptr; /* require bti c */
    return reinterpret_cast<Fn>(ptrauth_sign_unauthenticated((void *)addr, ptrauth_key_function_pointer, 0));
}

void installOverride(uint64_t *table, const uint16_t *divs, unsigned slot, void *fn)
{
    uint16_t div = divs[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&table[slot], div));
    table[slot] = (uint64_t)(uintptr_t)signedPtr;
}

void deriveBoardMac(uint8_t out[6])
{
    uint64_t seed = 0x0055463332334254ull; /* "TB323FU\0" fallback */
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            uint64_t chip = 0;
            memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
            if (chip != 0) seed = chip;
        }
        chosen->release();
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) {
        h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned i = 0; i < 6; ++i) {
        out[i] = (uint8_t)(h >> (8 * i));
    }
    out[0] = (uint8_t)((out[0] & 0xfeu) | 0x02u);
}

/* ---- IOEthernetInterface (BaldurWifiInterface) overrides ---- */

const OSMetaClass *if_getMetaClass(const void *) { return gIfaceMeta; }
const char *if_getNamePrefix(const void *) { return "en"; }

SInt32 if_performCommand(void *self, void *controller, unsigned long cmd, void *arg0, void *arg1)
{
    if (cmd == kSiocSA80211 || cmd == kSiocGA80211) {
        int (*req)(unsigned long, void *) = gWifiRequest;
        if (!req || !arg1) return ENXIO;
        return req(cmd, arg1);
    }
    typedef SInt32 (*PerfFn)(void *, void *, unsigned long, void *, void *);
    return ifaceSlot<PerfFn>(kIfSlotPerformCommand)(self, controller, cmd, arg0, arg1);
}

IOReturn if_newUserClient(void *self, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    if (type != 0) {
        typedef IOReturn (*UcFn)(void *, task_t, void *, UInt32, IOUserClient **);
        return ifaceSlot<UcFn>(kIfSlotNewUserClient)(self, owningTask, securityID, type, handler);
    }
    if (!gWifiKernelRequest) return kIOReturnNotReady;
    BaldurWifiUserClient *client = OSTypeAlloc(BaldurWifiUserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    IOService *svc = reinterpret_cast<IOService *>(self);
    if (!client->attach(svc)) { client->release(); return kIOReturnError; }
    if (!client->start(svc)) { client->detach(svc); client->release(); return kIOReturnError; }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn if_attachToDataLinkLayer(void *self, IOOptionBits options, void *parameter)
{
    typedef void (*SetSubFn)(void *, uint32_t);
    if (SetSubFn setSub = resolvedKextFn<SetSubFn>(BALDUR_ETH_SET_SUBTYPE_VA)) {
        setSub(self, IFNET_SUBFAMILY_WIFI);
    }
    typedef IOReturn (*AttachDlFn)(void *, IOOptionBits, void *);
    IOReturn rc = ifaceSlot<AttachDlFn>(kIfSlotAttachToDataLink)(self, options, parameter);
    if (rc == kIOReturnSuccess) {
        typedef uint32_t (*UnitFn)(const void *);
        uint32_t unit = ifaceSlot<UnitFn>(kIfSlotGetUnitNumber)(self);
        char name[16];
        snprintf(name, sizeof(name), "en%u", unit);
        reinterpret_cast<IOService *>(self)->setProperty("IOInterfaceName", name);
    }
    return rc;
}

/* ---- IOEthernetController (BaldurEthernet) overrides ---- */

const OSMetaClass *eth_getMetaClass(const void *) { return gEthMeta; }
uint32_t eth_getFeatures(const void *) { return kIONetworkFeatureNoBSDWait; }

void *eth_createInterface(void *self)
{
    if (!gIfaceAdopted) {
        typedef void *(*CreateIfFn)(void *);
        return familySlot<CreateIfFn>(kSlotCreateInterface)(self);
    }
    BaldurEthIfaceObj *obj = (BaldurEthIfaceObj *)OSObject::operator new(sizeof(BaldurEthIfaceObj));
    if (!obj) return nullptr;
    memset(obj, 0, sizeof(BaldurEthIfaceObj));

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)gIfaceC2Addr, ptrauth_key_function_pointer, 0));
    c2(obj, gIfaceMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedIfaceVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    typedef bool (*InitIfFn)(void *, void *);
    if (!ifaceSlot<InitIfFn>(kIfSlotInitWithCtrl)(obj, self)) {
        reinterpret_cast<OSObject *>(obj)->release();
        return nullptr;
    }
    return obj;
}

IOReturn eth_getHardwareAddress(void *self, void *out)
{
    if (!self || !out) return kIOReturnBadArgument;
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    memcpy(out, obj->mac, sizeof(obj->mac));
    return kIOReturnSuccess;
}

void ethApplyLink(BaldurEthObj *obj, bool up)
{
    typedef bool (*SetLinkFn)(void *, uint32_t, const void *, uint64_t, void *);
    SetLinkFn setLink = familySlot<SetLinkFn>(kSlotSetLinkStatus);
    if (up) {
        setLink(obj, kIONetworkLinkValid | kIONetworkLinkActive, obj->medium,
                obj->linkSpeedBps ? obj->linkSpeedBps : 1000000000ULL, nullptr);
    } else {
        setLink(obj, kIONetworkLinkValid, nullptr, 0ULL, nullptr);
    }
}

IOReturn eth_enable(void *self, void *)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    obj->enabled = true;
    ethApplyLink(obj, !gWifiOutput || gWifiLink);
    return kIOReturnSuccess;
}

IOReturn eth_disable(void *self, void *)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    obj->enabled = false;
    ethApplyLink(obj, false);
    return kIOReturnSuccess;
}

uint32_t eth_outputPacket(void *self, void *mbuf, void *)
{
    int (*outFn)(mbuf_t) = gWifiOutput;
    if (outFn) {
        return static_cast<uint32_t>(outFn(reinterpret_cast<mbuf_t>(mbuf)));
    }
    if (mbuf) {
        typedef void (*FreePktFn)(void *, void *, uint32_t);
        familySlot<FreePktFn>(kSlotFreePacket)(self, mbuf, 0);
    }
    return ENOBUFS;
}

IOReturn eth_setMulticastMode(void *, bool) { return kIOReturnSuccess; }
IOReturn eth_setMulticastList(void *, void *, uint32_t) { return kIOReturnSuccess; }
IOReturn eth_setPromiscuousMode(void *, bool) { return kIOReturnSuccess; }

bool eth_start(void *self, IOService *provider)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    deriveBoardMac(obj->mac);
    obj->linkSpeedBps = 1000000000ULL;
    printf("BALDUR Ethernet: start en0 MAC %02x:%02x:%02x:%02x:%02x:%02x (Wi-Fi ready=%d)\n",
           obj->mac[0], obj->mac[1], obj->mac[2], obj->mac[3], obj->mac[4], obj->mac[5],
           gIfaceAdopted ? 1 : 0);

    typedef bool (*BaseStartFn)(void *, IOService *);
    if (!familySlot<BaseStartFn>(kSlotStart)(self, provider)) {
        printf("BALDUR Ethernet: base IONetworkController::start failed\n");
        return false;
    }

    /* Publish IEEE 802.11 medium so macOS SystemConfiguration / airportd see en0 as Wi-Fi. */
    typedef OSObject *(*MedNewFn)(uint32_t, uint64_t, uint32_t, uint32_t, const char *);
    typedef bool (*MedAddFn)(OSDictionary *, const OSObject *);
    typedef const void *(*MedGetFn)(const OSDictionary *, uint32_t, uint32_t);
    typedef bool (*PubMedFn)(void *, const OSDictionary *);
    typedef const OSDictionary *(*GetDictFn)(const void *);
    typedef bool (*SelMedFn)(void *, const void *);

    MedNewFn medNew = resolvedKextFn<MedNewFn>(BALDUR_ETH_MEDIUM_NEW_VA);
    MedAddFn medAdd = resolvedKextFn<MedAddFn>(BALDUR_ETH_MEDIUM_ADD_VA);
    MedGetFn medGet = resolvedKextFn<MedGetFn>(BALDUR_ETH_MEDIUM_GET_VA);
    if (medNew && medAdd && medGet) {
        OSDictionary *media = OSDictionary::withCapacity(1);
        OSObject *m = medNew(kIOMediumIEEE80211Auto, 1000000000ULL, 0, 0, nullptr);
        if (media && m && medAdd(media, m) &&
            familySlot<PubMedFn>(kSlotPublishMediumDict)(self, media)) {
            const OSDictionary *dict = familySlot<GetDictFn>(kSlotGetMediumDict)(self);
            if (dict) {
                obj->medium = medGet(dict, kIOMediumIEEE80211Auto, 0);
                if (obj->medium) {
                    (void)familySlot<SelMedFn>(kSlotSetSelectedMedium)(self, obj->medium);
                }
            }
        }
        OSSafeReleaseNULL(m);
        OSSafeReleaseNULL(media);
    }

    svc->setProperty("IOBuiltin", true);
    if (gIfaceAdopted) {
        svc->setProperty("IOClassNameOverride", "IO80211Controller");
    }

    typedef bool (*AttachIfFn)(void *, IOService **, bool);
    IOService *iface = nullptr;
    if (!familySlot<AttachIfFn>(kSlotAttachInterface)(self, &iface, false) || !iface) {
        printf("BALDUR Ethernet: attachInterface failed\n");
        return false;
    }
    if (gIfaceAdopted) {
        iface->setProperty("IO80211InterfaceRole", "Infrastructure");
        iface->setProperty("NativeSandboxGrantProcess",
                           "airportd,sharingd,wifivelocityd,wifip2pd,rapportd");
    }
    iface->registerService();
    obj->iface = iface;
    printf("BALDUR Ethernet: en0 interface attached (%p, wifi=%d)\n", (void *)iface, gIfaceAdopted ? 1 : 0);
    return true;
}

void eth_stop(void *self, IOService *provider)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    if (obj->iface) {
        typedef void (*DetachIfFn)(void *, IOService *, bool);
        familySlot<DetachIfFn>(kSlotDetachInterface)(self, obj->iface, true);
        obj->iface->release();
        obj->iface = nullptr;
    }
    typedef void (*BaseStopFn)(void *, IOService *);
    familySlot<BaseStopFn>(kSlotStop)(self, provider);
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

void ethernetWorker(void *, wait_result_t)
{
    const OSMetaClass *ioEthMeta = findMetaClass("IOEthernetController");
    if (!ioEthMeta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
        ioEthMeta = findMetaClass("IOEthernetController");
    }
    if (!ioEthMeta || ioEthMeta->getClassSize() != BALDUR_ETH_INSTANCE_SIZE) {
        printf("BALDUR Ethernet: IOEthernetController missing or size mismatch\n");
        thread_terminate(current_thread());
        return;
    }

    uintptr_t slide = (uintptr_t)ioEthMeta - BALDUR_ETH_METACLASS_VA;
    if ((slide & 0x3fffull) != 0) {
        thread_terminate(current_thread());
        return;
    }
    gEthSlide = slide;

    uintptr_t liveVtableAddr = BALDUR_ETH_VTABLE_VA + slide;
    uintptr_t c2Addr = BALDUR_ETH_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || !canonicalKernelVa(c2Addr)) {
        thread_terminate(current_thread());
        return;
    }
    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue != 0xd503245fu) {
        printf("BALDUR Ethernet: C2 prologue %08x != bti c\n", c2Prologue);
        thread_terminate(current_thread());
        return;
    }

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < BALDUR_ETH_SLOT_COUNT; ++s) {
        uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveVtable[s],
                                                      ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            thread_terminate(current_thread());
            return;
        }
    }
    gLiveFamilyVtable = liveVtable;

    /* Also adopt IOEthernetInterface so en0 handles Apple80211 IOCTLs & UserClient. */
    const OSMetaClass *ioIfMeta = findMetaClass("IOEthernetInterface");
    uintptr_t liveIfVtAddr = BALDUR_ETH_IFACE_VTABLE_VA + slide;
    uintptr_t ifC2Addr = BALDUR_ETH_IFACE_C2_VA + slide;
    bool ifaceOk = (ioIfMeta && ioIfMeta->getClassSize() == BALDUR_ETH_IFACE_INSTANCE_SIZE &&
                    canonicalKernelVa(liveIfVtAddr) && canonicalKernelVa(ifC2Addr));
    if (ifaceOk) {
        uint32_t ifPrologue = 0;
        memcpy(&ifPrologue, (const void *)ifC2Addr, sizeof(ifPrologue));
        ifaceOk = (ifPrologue == 0xd503245fu);
    }
    if (ifaceOk) {
        const volatile uint64_t *liveIfVt = (const volatile uint64_t *)liveIfVtAddr;
        for (unsigned s = 0; s < BALDUR_ETH_IFACE_SLOT_COUNT; ++s) {
            uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveIfVt[s],
                                                          ptrauth_key_function_pointer);
            if (!canonicalKernelVa(target) || (target & 3u) != 0) {
                ifaceOk = false;
                break;
            }
        }
        if (ifaceOk) {
            gLiveIfaceVtable = liveIfVt;
            gIfaceC2Addr = ifC2Addr;
            for (unsigned s = 0; s < BALDUR_ETH_IFACE_SLOT_COUNT; ++s) {
                uint16_t div = baldur_eth_iface_slot_diversity[s];
                void *resigned = ptrauth_auth_and_resign(
                    (void *)(uintptr_t)liveIfVt[s],
                    ptrauth_key_function_pointer,
                    ptrauth_blend_discriminator((void *)(uintptr_t)&liveIfVt[s], div),
                    ptrauth_key_function_pointer,
                    ptrauth_blend_discriminator((void *)&gAdoptedIfaceVtable[s], div));
                gAdoptedIfaceVtable[s] = (uint64_t)(uintptr_t)resigned;
            }
            installOverride(gAdoptedIfaceVtable, baldur_eth_iface_slot_diversity, kIfSlotGetMetaClass, (void *)&if_getMetaClass);
            installOverride(gAdoptedIfaceVtable, baldur_eth_iface_slot_diversity, kIfSlotGetNamePrefix, (void *)&if_getNamePrefix);
            installOverride(gAdoptedIfaceVtable, baldur_eth_iface_slot_diversity, kIfSlotPerformCommand, (void *)&if_performCommand);
            installOverride(gAdoptedIfaceVtable, baldur_eth_iface_slot_diversity, kIfSlotNewUserClient, (void *)&if_newUserClient);
            installOverride(gAdoptedIfaceVtable, baldur_eth_iface_slot_diversity, kIfSlotAttachToDataLink, (void *)&if_attachToDataLinkLayer);
        }
    }

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    BaldurAdoptedMetaClass *metaObj = new (gEthMetaStorage) BaldurAdoptedMetaClass(
        "BaldurEthernet", ioEthMeta, (unsigned int)sizeof(BaldurEthObj));
    gEthMeta = metaObj;
    if (ifaceOk) {
        BaldurAdoptedMetaClass *ifMetaObj = new (gIfaceMetaStorage) BaldurAdoptedMetaClass(
            "BaldurWifiInterface", ioIfMeta, (unsigned int)sizeof(BaldurEthIfaceObj));
        gIfaceMeta = ifMetaObj;
        gIfaceAdopted = true;
    }
    (void)OSMetaClass::postModLoad(modHandle);

    for (unsigned s = 0; s < BALDUR_ETH_SLOT_COUNT; ++s) {
        uint16_t div = baldur_eth_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedVtable[s], div));
        gAdoptedVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotGetMetaClass,     (void *)&eth_getMetaClass);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotStart,            (void *)&eth_start);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotStop,             (void *)&eth_stop);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotOutputPacket,     (void *)&eth_outputPacket);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotGetFeatures,      (void *)&eth_getFeatures);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotCreateInterface,  (void *)&eth_createInterface);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotEnable,           (void *)&eth_enable);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotDisable,          (void *)&eth_disable);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotGetHwAddress,     (void *)&eth_getHardwareAddress);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotSetMulticastMode, (void *)&eth_setMulticastMode);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotSetMulticastList, (void *)&eth_setMulticastList);
    installOverride(gAdoptedVtable, baldur_eth_slot_diversity, kSlotSetPromiscMode,   (void *)&eth_setPromiscuousMode);

    BaldurEthObj *obj = (BaldurEthObj *)OSObject::operator new(sizeof(BaldurEthObj));
    if (!obj) { thread_terminate(current_thread()); return; }
    memset(obj, 0, sizeof(BaldurEthObj));

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)c2Addr, ptrauth_key_function_pointer, 0));
    c2(obj, gEthMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *resources = IOService::getResourceService();
    for (unsigned tries = 0; !resources && tries < 50; ++tries) {
        IOSleep(100);
        resources = IOService::getResourceService();
    }
    if (!resources) { thread_terminate(current_thread()); return; }

    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init()) { thread_terminate(current_thread()); return; }
    svc->setName("BaldurEthernet");
    if (!svc->attach(resources) || !svc->start(resources)) {
        svc->detach(resources);
        thread_terminate(current_thread());
        return;
    }
    svc->registerService();
    gActiveController = obj;
    printf("BALDUR Ethernet: registered en0 Wi-Fi/Ethernet controller (%p)\n", (void *)obj);
    thread_terminate(current_thread());
}

}  // namespace

extern "C" {

void baldur_ethernet_probe(void)
{
    uint32_t enabled = 1;
    if (PE_parse_boot_argn("en0", &enabled, sizeof(enabled)) && enabled == 0) {
        printf("BALDUR Ethernet: disabled by en0=0\n");
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(ethernetWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

bool baldur_ethernet_wifi_attach(int (*output)(mbuf_t),
                                 int (*request)(unsigned long, void *),
                                 int (*kernelRequest)(unsigned long, void *, void *, uint32_t))
{
    BaldurEthObj *ctrl = gActiveController;
    if (!ctrl || !output) return false;
    gWifiLink = false;
    gWifiRequest = request;
    gWifiKernelRequest = kernelRequest;
    gWifiOutput = output;
    if (ctrl->enabled) ethApplyLink(ctrl, false);
    printf("BALDUR Ethernet: WCN7860 Wi-Fi 7 stack attached to en0\n");
    return true;
}

void baldur_ethernet_wifi_link(bool up)
{
    gWifiLink = up;
    BaldurEthObj *ctrl = gActiveController;
    if (ctrl && ctrl->enabled) ethApplyLink(ctrl, up);
}

void baldur_ethernet_wifi_speed(uint64_t bps)
{
    BaldurEthObj *ctrl = gActiveController;
    if (!ctrl) return;
    uint64_t clamped = bps > 1000000000ULL ? bps : 1000000000ULL;
    if (clamped == ctrl->linkSpeedBps) return;
    ctrl->linkSpeedBps = clamped;
    if (ctrl->enabled && gWifiLink) ethApplyLink(ctrl, true);
}

ifnet_t baldur_ethernet_ifnet(void)
{
    BaldurEthObj *ctrl = gActiveController;
    if (!ctrl || !ctrl->iface || !gLiveIfaceVtable) return nullptr;
    typedef ifnet_t (*GetIfnetFn)(const void *);
    return ifaceSlot<GetIfnetFn>(kIfSlotGetIfnet)(ctrl->iface);
}

} /* extern "C" */
