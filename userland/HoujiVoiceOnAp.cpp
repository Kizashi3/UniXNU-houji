// SPDX-License-Identifier: BSD-2-Clause
// Enable iOS 18.6.2 (22G100) native VoiceOnAP (AVCRTPStackController / avconferenced)
// on Xiaomi 14 (houji, SM8650) so VoLTE / VoNR voice RTP/RTCP + AMR-WB/EVS runs on the AP
// over pdp_ip1 + CoreAudio (HoujiAudio.driver) instead of Apple-private baseband MS (0x52).
//
// Zero hardcoded dyld_shared_cache offsets: uses pure exported symbol __DATA,__interpose.

#include <CoreFoundation/CoreFoundation.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>

namespace {

thread_local int gInVerifySig = 0;
std::atomic<uint32_t> gPlistPatched{0};
std::atomic<uint32_t> gShouldUseLogged{0};
std::atomic<uint32_t> gIsApOnlyLogged{0};
std::atomic<uint32_t> gFeatLogged{0};

static bool isCommCenter(void) {
    const char *p = getprogname();
    return p && strcmp(p, "CommCenter") == 0;
}

static CFMutableDictionaryRef ensureMutableSubdict(CFMutableDictionaryRef parent, CFStringRef key) {
    CFTypeRef cur = CFDictionaryGetValue(parent, key);
    CFMutableDictionaryRef sub = nullptr;
    if (cur && CFGetTypeID(cur) == CFDictionaryGetTypeID()) {
        sub = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)cur);
    } else {
        sub = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
    }
    if (sub) {
        CFDictionarySetValue(parent, key, sub);
        CFRelease(sub);
        return (CFMutableDictionaryRef)CFDictionaryGetValue(parent, key);
    }
    return nullptr;
}

static void applyVoiceOnApKeys(CFMutableDictionaryRef imsCfg) {
    /* IMSConfig.Media.VoiceOnAP.EnableAPOnlyMode = true */
    CFMutableDictionaryRef media = ensureMutableSubdict(imsCfg, CFSTR("Media"));
    if (media) {
        CFMutableDictionaryRef voap = ensureMutableSubdict(media, CFSTR("VoiceOnAP"));
        if (voap) {
            CFDictionarySetValue(voap, CFSTR("EnableAPOnlyMode"), kCFBooleanTrue);
        }
    }
    /* IMSConfig.Internal.UseAPMediaStack = true, AllowRTPStackHandover = false */
    CFMutableDictionaryRef internal = ensureMutableSubdict(imsCfg, CFSTR("Internal"));
    if (internal) {
        CFDictionarySetValue(internal, CFSTR("UseAPMediaStack"), kCFBooleanTrue);
        CFDictionarySetValue(internal, CFSTR("AllowRTPStackHandover"), kCFBooleanFalse);
    }
}

static bool dictLooksLikeImsContainer(CFDictionaryRef dict) {
    if (!dict) return false;
    if (CFDictionaryContainsKey(dict, CFSTR("IMSConfig"))) return true;
    /* Some carrier override plists or sub-dictionaries may hold IMSConfig keys directly. */
    if (CFDictionaryContainsKey(dict, CFSTR("VoiceOnAP")) ||
        (CFDictionaryContainsKey(dict, CFSTR("Media")) &&
         CFDictionaryContainsKey(dict, CFSTR("Signaling")))) {
        return true;
    }
    return false;
}

/* Consumes nothing; returns a new retained CFDictionaryRef if patched, else NULL. */
static CFDictionaryRef maybePatchPlistDict(CFDictionaryRef dict, const char *origin) {
    if (!dict || gInVerifySig > 0 || !isCommCenter()) return nullptr;
    if (CFGetTypeID(dict) != CFDictionaryGetTypeID()) return nullptr;
    if (!dictLooksLikeImsContainer(dict)) return nullptr;

    CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, dict);
    if (!copy) return nullptr;

    if (CFDictionaryContainsKey(copy, CFSTR("IMSConfig"))) {
        CFMutableDictionaryRef ims = ensureMutableSubdict(copy, CFSTR("IMSConfig"));
        if (ims) applyVoiceOnApKeys(ims);
    } else if (CFDictionaryContainsKey(copy, CFSTR("VoiceOnAP"))) {
        CFMutableDictionaryRef voap = ensureMutableSubdict(copy, CFSTR("VoiceOnAP"));
        if (voap) CFDictionarySetValue(voap, CFSTR("EnableAPOnlyMode"), kCFBooleanTrue);
    } else {
        applyVoiceOnApKeys(copy);
    }

    uint32_t n = gPlistPatched.fetch_add(1, std::memory_order_relaxed);
    if (n < 8u) {
        os_log_error(OS_LOG_DEFAULT,
                     "HoujiVoiceOnAp: patched IMSConfig via %{public}s (#%u: EnableAPOnlyMode=1, UseAPMediaStack=1, AllowRTPStackHandover=0)",
                     origin, n + 1u);
    }
    return copy;
}

} // namespace

/* Exact ARM64e C++ ABI wrapper matching ctu::cf::CFSharedRef<const __CFDictionary> (x8 sret). */
struct CFSharedRefDict {
    CFDictionaryRef ptr;
    CFSharedRefDict() : ptr(nullptr) {}
    CFSharedRefDict(CFDictionaryRef p) : ptr(p) {}
    CFSharedRefDict(const CFSharedRefDict &o) : ptr(o.ptr) {
        if (ptr) CFRetain(ptr);
    }
    ~CFSharedRefDict() {
        if (ptr) CFRelease(ptr);
    }
};

/* External private C++ symbols (bound via cleanroom .tbd stubs at build time). */
extern "C" {

bool _os_feature_enabled_impl(const char *domain, const char *feature);

bool orig_shouldUseAPMediaStack(bool isWifi, bool isAPOnlyMode, bool isCS)
    __asm__("__ZN2sd28IMSSubscriberConfigInterface21shouldUseAPMediaStackEbbb");

bool orig_isAPOnlyMode(const void *self, bool flag)
    __asm__("__ZNK2sd19IMSSubscriberConfig12isAPOnlyModeEb");

uint32_t orig_VerifyCarrierBundleSignature(const void *pathStr, uint32_t sigType, uint32_t keyType)
    __asm__("__Z28VerifyCarrierBundleSignatureRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType16SignatureKeyType");

uint32_t orig_VerifyCarrierBundleSignatureForType(const void *pathStr, uint32_t sigType)
    __asm__("__Z35VerifyCarrierBundleSignatureForTypeRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType");

uint32_t orig_VerifyCarrierBundleVersionsXMLSignatureWithKeyType(CFDictionaryRef dict, uint32_t fmt, uint32_t sigType, uint32_t keyType)
    __asm__("__Z50VerifyCarrierBundleVersionsXMLSignatureWithKeyTypePK14__CFDictionary16CBVersionsFormat15CBSignatureType16SignatureKeyType");

} // extern "C"

extern CFSharedRefDict orig_dictAfterMergingPlistsAtPath(const void *pathStr, const void *fileVec)
    __asm__("__Z28dictAfterMergingPlistsAtPathRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEERKNS_6vectorIS5_NS3_IS5_EEEE");

static bool houji_shouldUseAPMediaStack(bool isWifi, bool isAPOnlyMode, bool isCS) {
    if (!isCommCenter()) return orig_shouldUseAPMediaStack(isWifi, isAPOnlyMode, isCS);
    const bool result = !isCS;
    uint32_t n = gShouldUseLogged.fetch_add(1, std::memory_order_relaxed);
    if (n < 8u) {
        os_log_error(OS_LOG_DEFAULT,
                     "HoujiVoiceOnAp: shouldUseAPMediaStack(wifi=%d apOnly=%d cs=%d) -> %d (#%u)",
                     isWifi ? 1 : 0, isAPOnlyMode ? 1 : 0, isCS ? 1 : 0, result ? 1 : 0, n + 1u);
    }
    return result;
}

static bool houji_os_feature_enabled_impl(const char *domain, const char *feature) {
    if (isCommCenter() && feature &&
        (strcmp(feature, "PSVoiceOnApUseSkywalk") == 0 ||
         strcmp(feature, "PSVoiceOnAPUseHandOverOpt") == 0)) {
        uint32_t n = gFeatLogged.fetch_add(1, std::memory_order_relaxed);
        if (n < 16u) {
            os_log_error(OS_LOG_DEFAULT,
                         "HoujiVoiceOnAp: _os_feature_enabled_impl(%{public}s, %{public}s) -> 0 (direct pdp_ip1, #%u)",
                         domain ? domain : "", feature, n + 1u);
        }
        return false;
    }
    return _os_feature_enabled_impl(domain, feature);
}

static bool houji_isAPOnlyMode(const void *self, bool flag) {
    if (!isCommCenter()) return orig_isAPOnlyMode(self, flag);
    uint32_t n = gIsApOnlyLogged.fetch_add(1, std::memory_order_relaxed);
    if (n < 8u) {
        os_log_error(OS_LOG_DEFAULT,
                     "HoujiVoiceOnAp: isAPOnlyMode(flag=%d) -> 1 (#%u)",
                     flag ? 1 : 0, n + 1u);
    }
    return true;
}

static CFPropertyListRef houji_CFPropertyListCreateWithData(
    CFAllocatorRef allocator, CFDataRef data, CFOptionFlags options,
    CFPropertyListFormat *format, CFErrorRef *error) {
    CFPropertyListRef res = CFPropertyListCreateWithData(allocator, data, options, format, error);
    if (res && gInVerifySig == 0 && CFGetTypeID(res) == CFDictionaryGetTypeID()) {
        CFDictionaryRef patched = maybePatchPlistDict((CFDictionaryRef)res, "CFPropertyListCreateWithData");
        if (patched) {
            CFRelease(res);
            return patched;
        }
    }
    return res;
}

static CFPropertyListRef houji_CFPropertyListCreateWithStream(
    CFAllocatorRef allocator, CFReadStreamRef stream, CFIndex streamLength,
    CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error) {
    CFPropertyListRef res = CFPropertyListCreateWithStream(allocator, stream, streamLength, options, format, error);
    if (res && gInVerifySig == 0 && CFGetTypeID(res) == CFDictionaryGetTypeID()) {
        CFDictionaryRef patched = maybePatchPlistDict((CFDictionaryRef)res, "CFPropertyListCreateWithStream");
        if (patched) {
            CFRelease(res);
            return patched;
        }
    }
    return res;
}

static CFSharedRefDict houji_dictAfterMergingPlistsAtPath(const void *pathStr, const void *fileVec) {
    CFSharedRefDict res = orig_dictAfterMergingPlistsAtPath(pathStr, fileVec);
    if (res.ptr && gInVerifySig == 0) {
        CFDictionaryRef patched = maybePatchPlistDict(res.ptr, "dictAfterMergingPlistsAtPath");
        if (patched) {
            CFRelease(res.ptr);
            res.ptr = patched;
        }
    }
    return res;
}

static uint32_t houji_VerifyCarrierBundleSignature(const void *pathStr, uint32_t sigType, uint32_t keyType) {
    gInVerifySig++;
    uint32_t r = orig_VerifyCarrierBundleSignature(pathStr, sigType, keyType);
    gInVerifySig--;
    return r;
}

static uint32_t houji_VerifyCarrierBundleSignatureForType(const void *pathStr, uint32_t sigType) {
    gInVerifySig++;
    uint32_t r = orig_VerifyCarrierBundleSignatureForType(pathStr, sigType);
    gInVerifySig--;
    return r;
}

static uint32_t houji_VerifyCarrierBundleVersionsXMLSignatureWithKeyType(
    CFDictionaryRef dict, uint32_t fmt, uint32_t sigType, uint32_t keyType) {
    gInVerifySig++;
    uint32_t r = orig_VerifyCarrierBundleVersionsXMLSignatureWithKeyType(dict, fmt, sigType, keyType);
    gInVerifySig--;
    return r;
}

struct houji_interpose_entry {
    const void *replacement;
    const void *original;
};

__attribute__((used))
static const struct houji_interpose_entry g_houji_voice_on_ap_interpose[]
    __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)houji_shouldUseAPMediaStack, (const void *)orig_shouldUseAPMediaStack },
    { (const void *)houji_isAPOnlyMode, (const void *)orig_isAPOnlyMode },
    { (const void *)houji_os_feature_enabled_impl, (const void *)_os_feature_enabled_impl },
    { (const void *)houji_CFPropertyListCreateWithData, (const void *)CFPropertyListCreateWithData },
    { (const void *)houji_CFPropertyListCreateWithStream, (const void *)CFPropertyListCreateWithStream },
    { (const void *)houji_dictAfterMergingPlistsAtPath, (const void *)orig_dictAfterMergingPlistsAtPath },
    { (const void *)houji_VerifyCarrierBundleSignature, (const void *)orig_VerifyCarrierBundleSignature },
    { (const void *)houji_VerifyCarrierBundleSignatureForType, (const void *)orig_VerifyCarrierBundleSignatureForType },
    { (const void *)houji_VerifyCarrierBundleVersionsXMLSignatureWithKeyType, (const void *)orig_VerifyCarrierBundleVersionsXMLSignatureWithKeyType },
};

__attribute__((constructor))
static void houji_voice_on_ap_init(void) {
    if (isCommCenter()) {
        os_log_error(OS_LOG_DEFAULT, "HoujiVoiceOnAp: loaded in CommCenter (VoiceOnAP / AVCRTPStackController active)");
    }
}
