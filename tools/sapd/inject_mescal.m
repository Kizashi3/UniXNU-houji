/*
 * libhouji-mescal.dylib: iOS 18.6.2 (22G100, arm64e) AMS Mescal hook delegating
 * X-Apple-ActionSignature generation to the local on-device sapd at 127.0.0.1:8099.
 *
 * Verified against 22G100 dyld_shared_cache_arm64e (AppleMediaServices, WeatherDaemon,
 * and NetworkServiceProxy):
 *   - -[AMSMescalSession signData:bag:error:]                  (@40@0:8@16@24^@32)
 *   - +[AMSMescal signatureFromData:type:bag:error:]           (@48@0:8@16q24@32^@40)
 *   - +[AMSMescal signatureFromData:type:bagContract:error:]   (@48@0:8@16q24@32^@40)
 *   - -[AMSMescalFairplaySession signData:bag:logKey:completionHandler:]
 *       (v48@0:8@"NSData"16@"<AMSBagProtocol>"24@"NSString"32@?<v@?@"NSData"@"NSError">40)
 *   - -[AMSMescalFairPlay signData:error:]                     (@32@0:8@16^@24)
 *   - -[AMSMescalFairPlay initWithMescalType:logKey:error:]    (@40@0:8q16@24^@32)
 *   - -[AMSMescalFairPlay isComplete]                          (B16@0:8)
 *   - -[NSPPrivateAccessTokenFetcher fetchTokenWithQueue:completionHandler:]
 *       (v32@0:8@16@?24, block descriptor PAC-stripped on arm64e)
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SAPD_URL "http://127.0.0.1:8099/sign"

static _Atomic unsigned gLogCount = 0;
static _Atomic bool gMescalHooked = false;
static _Atomic bool gPatHooked = false;
static _Thread_local int gInSapdSign = 0;
static const void *const kBareStandInKey = &kBareStandInKey;

static void
say(const char *format, ...)
{
	unsigned nlog = atomic_fetch_add_explicit(&gLogCount, 1u, memory_order_relaxed);
	if (nlog >= 96u) {
		return;
	}
	char line[320];
	va_list ap;
	va_start(ap, format);
	int n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	int fd = open("/dev/console", O_WRONLY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
	(void)write(STDERR_FILENO, line, (size_t)n);
}

static NSError *
sapd_unavailable_error(long httpStatus, NSInteger errCode)
{
	NSString *desc = [NSString stringWithFormat:@"houji sapd unavailable (http=%ld err=%ld)",
	    httpStatus, (long)errCode];
	return [NSError errorWithDomain:@"AMSErrorDomain" code:304 userInfo:@{
		NSLocalizedDescriptionKey: desc
	}];
}

static bool
should_fail_fast(long httpStatus, NSInteger errCode)
{
	if (httpStatus == 503) {
		return true;
	}
	if (httpStatus == 0 && (errCode == NSURLErrorCannotConnectToHost ||
	    errCode == NSURLErrorTimedOut ||
	    errCode == NSURLErrorNetworkConnectionLost)) {
		return true;
	}
	return false;
}

static NSURLSession *
sapd_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.timeoutIntervalForRequest = 8.0;
		cfg.timeoutIntervalForResource = 10.0;
		cfg.connectionProxyDictionary = @{};
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSData *
sapd_sign(NSData *data, long *outStatus, NSInteger *outErrCode)
{
	if (outStatus != NULL) {
		*outStatus = 0;
	}
	if (outErrCode != NULL) {
		*outErrCode = 0;
	}
	if (![data isKindOfClass:[NSData class]] || gInSapdSign > 0) {
		return nil;
	}
	gInSapdSign++;
	__block NSData *signature = nil;
	__block long httpStatus = 0;
	__block NSInteger errCode = 0;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);

	NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@SAPD_URL]];
	request.HTTPMethod = @"POST";
	request.HTTPBody = data;
	[request setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

	NSURLSessionDataTask *task = [sapd_session() dataTaskWithRequest:request
	    completionHandler:^(NSData *body, NSURLResponse *response, NSError *error) {
		    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
			    httpStatus = ((NSHTTPURLResponse *)response).statusCode;
		    }
		    if (error != nil) {
			    errCode = error.code;
		    }
		    if (httpStatus == 200 && body.length > 0) {
			    signature = [body copy];
		    }
		    dispatch_semaphore_signal(done);
	    }];
	[task resume];
	long waitRes = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
	if (waitRes != 0) {
		[task cancel];
		errCode = NSURLErrorTimedOut;
	}
	gInSapdSign--;
	if (outStatus != NULL) {
		*outStatus = httpStatus;
	}
	if (outErrCode != NULL) {
		*outErrCode = errCode;
	}
	return signature;
}

/* 1. -[AMSMescalSession signData:bag:error:] */
static id (*old_session_signData_err)(id, SEL, id, id, NSError **);

static id
new_session_signData_err(id self, SEL _cmd, id data, id bag, NSError **error)
{
	long st = 0;
	NSInteger ec = 0;
	NSData *signature = sapd_sign(data, &st, &ec);
	if (signature.length > 0) {
		say("HOUJI-MESCAL: [%s] session signData:bag:error: %lu B -> sapd %lu B\n",
		    getprogname(), (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	say("HOUJI-MESCAL: [%s] session signData:bag:error: %lu B -> sapd fail (http=%ld err=%ld)\n",
	    getprogname(), (unsigned long)([data isKindOfClass:[NSData class]] ? [data length] : 0),
	    st, (long)ec);
	if (should_fail_fast(st, ec)) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_session_signData_err(self, _cmd, data, bag, error);
}

/* 2. +[AMSMescal signatureFromData:type:bag:error:] */
static id (*old_mescal_sigFromData)(id, SEL, id, NSInteger, id, NSError **);

static id
new_mescal_sigFromData(id self, SEL _cmd, id data, NSInteger type, id bag, NSError **error)
{
	long st = 0;
	NSInteger ec = 0;
	NSData *signature = sapd_sign(data, &st, &ec);
	if (signature.length > 0) {
		say("HOUJI-MESCAL: [%s] +signatureFromData:type:%ld %lu B -> sapd %lu B\n",
		    getprogname(), (long)type, (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	say("HOUJI-MESCAL: [%s] +signatureFromData:type:%ld %lu B -> sapd fail (http=%ld err=%ld)\n",
	    getprogname(), (long)type,
	    (unsigned long)([data isKindOfClass:[NSData class]] ? [data length] : 0),
	    st, (long)ec);
	if (should_fail_fast(st, ec)) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_mescal_sigFromData(self, _cmd, data, type, bag, error);
}

/* 3. +[AMSMescal signatureFromData:type:bagContract:error:] */
static id (*old_mescal_sigFromDataContract)(id, SEL, id, NSInteger, id, NSError **);

static id
new_mescal_sigFromDataContract(id self, SEL _cmd, id data, NSInteger type, id contract, NSError **error)
{
	long st = 0;
	NSInteger ec = 0;
	NSData *signature = sapd_sign(data, &st, &ec);
	if (signature.length > 0) {
		say("HOUJI-MESCAL: [%s] +signatureFromData:bagContract:type:%ld %lu B -> sapd %lu B\n",
		    getprogname(), (long)type, (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	if (should_fail_fast(st, ec)) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_mescal_sigFromDataContract(self, _cmd, data, type, contract, error);
}

/*
 * 4. -[AMSMescalFairplaySession signData:bag:logKey:completionHandler:]
 *    Verified in 22G100 AppleMediaServices: handles +[AMSMescal signaturePromiseFromData:type:bag:],
 *    +[AMSMescal signaturePromiseFromRequest:type:bag:], -[AMSMescalSession signData:bag:], and
 *    WeatherDaemon WDSJWTMescalSigner (weatherd).
 */
static void (*old_fpSession_signData)(id, SEL, id, id, id, id);

static void
new_fpSession_signData(id self, SEL _cmd, id data, id bag, id logKey, id completionHandler)
{
	if (![data isKindOfClass:[NSData class]] || completionHandler == nil || gInSapdSign > 0) {
		old_fpSession_signData(self, _cmd, data, bag, logKey, completionHandler);
		return;
	}

	NSData *payload = [data copy];
	void (^done)(NSData *, NSError *) = (void (^)(NSData *, NSError *))[completionHandler copy];

	NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@SAPD_URL]];
	request.HTTPMethod = @"POST";
	request.HTTPBody = payload;
	[request setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

	NSURLSessionDataTask *task = [sapd_session() dataTaskWithRequest:request
	    completionHandler:^(NSData *body, NSURLResponse *response, NSError *error) {
		    long httpStatus = 0;
		    NSInteger errCode = 0;
		    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
			    httpStatus = ((NSHTTPURLResponse *)response).statusCode;
		    }
		    if (error != nil) {
			    errCode = error.code;
		    }
		    if (httpStatus == 200 && body.length > 0) {
			    NSData *sig = [body copy];
			    say("HOUJI-MESCAL: [%s] FairplaySession async %lu B -> sapd %lu B\n",
			        getprogname(), (unsigned long)payload.length, (unsigned long)sig.length);
			    done(sig, nil);
			    return;
		    }
		    say("HOUJI-MESCAL: [%s] FairplaySession async %lu B -> sapd fail (http=%ld err=%ld)\n",
		        getprogname(), (unsigned long)payload.length, httpStatus, (long)errCode);
		    if (should_fail_fast(httpStatus, errCode)) {
			    done(nil, sapd_unavailable_error(httpStatus, errCode));
			    return;
		    }
		    old_fpSession_signData(self, _cmd, payload, bag, logKey, done);
	    }];
	[task resume];
}

/* 5. -[AMSMescalFairPlay signData:error:] */
static id (*old_fp_signData)(id, SEL, id, NSError **);

static id
new_fp_signData(id self, SEL _cmd, id data, NSError **error)
{
	long st = 0;
	NSInteger ec = 0;
	NSData *signature = sapd_sign(data, &st, &ec);
	if (signature.length > 0) {
		say("HOUJI-MESCAL: [%s] FairPlay signData:error: %lu B -> sapd %lu B\n",
		    getprogname(), (unsigned long)[data length], (unsigned long)signature.length);
		if (error != NULL) {
			*error = nil;
		}
		return signature;
	}
	if (should_fail_fast(st, ec) || objc_getAssociatedObject(self, kBareStandInKey) != nil) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_fp_signData(self, _cmd, data, error);
}

/*
 * 6. -[AMSMescalFairPlay initWithMescalType:logKey:error:] (22G100 replacement for initWithMescalType:error:)
 *
 * CRITICAL under -fobjc-arc: Objective-C init-family methods consume self (+1) and return
 * an owned (+1) object. Both original IMP pointer and replacement MUST carry
 * ns_consumed + ns_returns_retained so ARC does NOT autorelease the returned instance.
 */
typedef id (*fp_init_logkey_imp_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id, NSError **)
    __attribute__((ns_returns_retained));
typedef id (*fp_init_imp_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, NSError **)
    __attribute__((ns_returns_retained));

static fp_init_logkey_imp_t old_fp_initLogKey;
static fp_init_imp_t old_fp_initType;

static id
make_bare_fp_standin(NSInteger type, const char *selName)
{
	say("HOUJI-MESCAL: [%s] AMSMescalFairPlay %s(%ld) failed -> bare stand-in for sapd\n",
	    getprogname(), selName, (long)type);
	id bare = class_createInstance(objc_getClass("AMSMescalFairPlay"), 0);
	if (bare != nil) {
		objc_setAssociatedObject(bare, kBareStandInKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return bare;
}

static id
new_fp_initLogKey(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, id logKey, NSError **error)
    __attribute__((ns_returns_retained));

static id
new_fp_initLogKey(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, id logKey, NSError **error)
{
	NSError *e = nil;
	id result = old_fp_initLogKey(self, _cmd, type, logKey, &e);
	if (result != nil) {
		if (error != NULL) {
			*error = e;
		}
		return result;
	}
	if (error != NULL) {
		*error = nil;
	}
	return make_bare_fp_standin(type, "initWithMescalType:logKey:error:");
}

static id
new_fp_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, NSError **error)
    __attribute__((ns_returns_retained));

static id
new_fp_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, NSError **error)
{
	NSError *e = nil;
	id result = old_fp_initType(self, _cmd, type, &e);
	if (result != nil) {
		if (error != NULL) {
			*error = e;
		}
		return result;
	}
	if (error != NULL) {
		*error = nil;
	}
	return make_bare_fp_standin(type, "initWithMescalType:error:");
}

/* 7. -[AMSMescalFairPlay isComplete] */
static BOOL (*old_fp_isComplete)(id, SEL);

static BOOL
new_fp_isComplete(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

/* 8. Fast-fail Private Access Token (NSPPrivateAccessTokenFetcher) to avoid 30s promise hang */
static void (*old_pat_fetch)(id, SEL, dispatch_queue_t, id);

static const char *
block_signature(id block)
{
	struct block_descriptor_raw {
		unsigned long reserved, size;
		void *rest[3];
	};
	struct block_literal_raw {
		void *isa;
		int flags, reserved;
		void *invoke;
		struct block_descriptor_raw *descriptor;
	};
	const struct block_literal_raw *b = (__bridge const void *)block;

	if (block == nil || (b->flags & (1 << 30)) == 0 || b->descriptor == NULL) {
		return NULL;
	}
#if __has_feature(ptrauth_calls)
	const struct block_descriptor_raw *desc =
	    (const struct block_descriptor_raw *)ptrauth_strip((void *)b->descriptor, ptrauth_key_asda);
#else
	const struct block_descriptor_raw *desc = b->descriptor;
#endif
	if (desc == NULL) {
		return NULL;
	}
	return (const char *)desc->rest[(b->flags & (1 << 25)) != 0 ? 2 : 0];
}

static void
new_pat_fetch(id self, SEL cmd, dispatch_queue_t queue, id handler)
{
	const char *sig = block_signature(handler);
	if (sig == NULL || strcmp(sig, "v24@?0@\"NSData\"8@\"NSError\"16") != 0) {
		old_pat_fetch(self, cmd, queue, handler);
		return;
	}
	say("HOUJI-MESCAL: [%s] Private Access Token refused fast\n", getprogname());
	void (^done)(NSData *, NSError *) = (void (^)(NSData *, NSError *))[handler copy];
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain" code:1 userInfo:@{
		NSLocalizedDescriptionKey: @"Private Access Tokens are not available on this device"
	}];
	dispatch_async(queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		done(nil, err);
	});
}

static void
hook_mescal(void)
{
	if (atomic_load_explicit(&gMescalHooked, memory_order_acquire)) {
		return;
	}
	Class clsSession = objc_getClass("AMSMescalSession");
	Class clsMescal = objc_getClass("AMSMescal");
	Class clsFPSession = objc_getClass("AMSMescalFairplaySession");
	Class clsFP = objc_getClass("AMSMescalFairPlay");

	if (clsSession == Nil && clsMescal == Nil && clsFPSession == Nil && clsFP == Nil) {
		return;
	}
	bool expected = false;
	if (!atomic_compare_exchange_strong(&gMescalHooked, &expected, true)) {
		return;
	}

	int hooked = 0;

	if (clsSession != Nil) {
		Method m = class_getInstanceMethod(clsSession, sel_registerName("signData:bag:error:"));
		if (m != NULL) {
			old_session_signData_err = (id (*)(id, SEL, id, id, NSError **))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_session_signData_err);
			hooked++;
		}
	}

	if (clsMescal != Nil) {
		Method m1 = class_getClassMethod(clsMescal, sel_registerName("signatureFromData:type:bag:error:"));
		if (m1 != NULL) {
			old_mescal_sigFromData = (id (*)(id, SEL, id, NSInteger, id, NSError **))method_getImplementation(m1);
			method_setImplementation(m1, (IMP)new_mescal_sigFromData);
			hooked++;
		}
		Method m2 = class_getClassMethod(clsMescal, sel_registerName("signatureFromData:type:bagContract:error:"));
		if (m2 != NULL) {
			old_mescal_sigFromDataContract = (id (*)(id, SEL, id, NSInteger, id, NSError **))method_getImplementation(m2);
			method_setImplementation(m2, (IMP)new_mescal_sigFromDataContract);
			hooked++;
		}
	}

	if (clsFPSession != Nil) {
		Method mAsync = class_getInstanceMethod(clsFPSession,
		    sel_registerName("signData:bag:logKey:completionHandler:"));
		if (mAsync != NULL) {
			old_fpSession_signData = (void (*)(id, SEL, id, id, id, id))method_getImplementation(mAsync);
			method_setImplementation(mAsync, (IMP)new_fpSession_signData);
			hooked++;
		}
	}

	if (clsFP != Nil) {
		Method mSign = class_getInstanceMethod(clsFP, sel_registerName("signData:error:"));
		if (mSign != NULL) {
			old_fp_signData = (id (*)(id, SEL, id, NSError **))method_getImplementation(mSign);
			method_setImplementation(mSign, (IMP)new_fp_signData);
			hooked++;
		}
		Method mInitLogKey = class_getInstanceMethod(clsFP, sel_registerName("initWithMescalType:logKey:error:"));
		if (mInitLogKey != NULL) {
			old_fp_initLogKey = (fp_init_logkey_imp_t)method_getImplementation(mInitLogKey);
			method_setImplementation(mInitLogKey, (IMP)new_fp_initLogKey);
			hooked++;
		}
		Method mInit = class_getInstanceMethod(clsFP, sel_registerName("initWithMescalType:error:"));
		if (mInit != NULL) {
			old_fp_initType = (fp_init_imp_t)method_getImplementation(mInit);
			method_setImplementation(mInit, (IMP)new_fp_initType);
			hooked++;
		}
		Method mDone = class_getInstanceMethod(clsFP, sel_registerName("isComplete"));
		if (mDone != NULL) {
			old_fp_isComplete = (BOOL (*)(id, SEL))method_getImplementation(mDone);
			method_setImplementation(mDone, (IMP)new_fp_isComplete);
			hooked++;
		}
	}

	const char *prog = getprogname();
	say("HOUJI-MESCAL: [%s] active (hooked=%d, sapd=%s)\n", prog ? prog : "?", hooked, SAPD_URL);
}

static void
hook_pat_fetcher(void)
{
	if (atomic_load_explicit(&gPatHooked, memory_order_acquire)) {
		return;
	}
	Class fetcher = objc_getClass("NSPPrivateAccessTokenFetcher");
	Method m = fetcher != Nil
	    ? class_getInstanceMethod(fetcher, sel_registerName("fetchTokenWithQueue:completionHandler:"))
	    : NULL;
	if (m == NULL) {
		return;
	}
	bool expected = false;
	if (!atomic_compare_exchange_strong(&gPatHooked, &expected, true)) {
		return;
	}
	old_pat_fetch = (void (*)(id, SEL, dispatch_queue_t, id))method_getImplementation(m);
	method_setImplementation(m, (IMP)new_pat_fetch);
	say("HOUJI-MESCAL: [%s] hooked NSPPrivateAccessTokenFetcher\n", getprogname());
}

static void
on_image_added(const struct mach_header *header, intptr_t slide)
{
	(void)slide;
	bool needMescal = !atomic_load_explicit(&gMescalHooked, memory_order_acquire);
	bool needPat = !atomic_load_explicit(&gPatHooked, memory_order_acquire);
	if ((!needMescal && !needPat) || header == NULL || header->magic != MH_MAGIC_64) {
		return;
	}
	const struct load_command *cmd =
	    (const struct load_command *)((const struct mach_header_64 *)(const void *)header + 1);
	const char *name = NULL;
	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (cmd->cmd == LC_ID_DYLIB) {
			name = (const char *)cmd +
			    ((const struct dylib_command *)(const void *)cmd)->dylib.name.offset;
			break;
		}
		cmd = (const struct load_command *)(const void *)((const char *)cmd + cmd->cmdsize);
	}
	const char *base = name != NULL ? strrchr(name, '/') : NULL;
	if (base == NULL) {
		return;
	}
	if (needMescal && strcmp(base + 1, "AppleMediaServices") == 0) {
		hook_mescal();
	} else if (needPat && strcmp(base + 1, "NetworkServiceProxy") == 0) {
		hook_pat_fetcher();
	}
}

__attribute__((constructor))
static void
houji_mescal_init(void)
{
	const char *prog = getprogname();
	if (prog != NULL && strcmp(prog, "locationd") == 0) {
		return;
	}

	hook_mescal();
	hook_pat_fetcher();
	_dyld_register_func_for_add_image(on_image_added);
}
