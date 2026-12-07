/*
 * libhouji-mescal.dylib: iOS 16.7.16 (20H392) AMS Mescal hook delegating
 * X-Apple-ActionSignature generation to the local on-device sapd at 127.0.0.1:8099.
 *
 * Adapted from HakiOS components/apple-id/src/inject_mescal.m with exact iOS 16.7.16
 * AppleMediaServices selectors verified from 20H392 dyld_shared_cache_arm64:
 *   - -[AMSMescalSession signData:bag:error:]                  (@40@0:8@16@24^@32)
 *   - +[AMSMescal signatureFromData:type:bag:error:]           (@48@0:8@16q24@32^@40)
 *   - +[AMSMescal signatureFromData:type:bagContract:error:]   (@48@0:8@16q24@32^@40)
 *   - -[AMSMescalFairPlay signData:error:]                     (@32@0:8@16^@24)
 *   - -[AMSMescalFairPlay initWithMescalType:error:]           (@32@0:8q16^@24)
 *   - -[AMSMescalFairPlay isComplete]                          (B16@0:8)
 *   - -[NSPPrivateAccessTokenFetcher fetchTokenWithQueue:completionHandler:] (v32@0:8@16@?24)
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SAPD_URL "http://127.0.0.1:8099/sign"

static _Atomic unsigned gLogCount = 0;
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

/* 1. -[AMSMescalSession signData:bag:error:] (primary iOS 16 entry) */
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
	if (st == 503) {
		/* sapd is alive and warming up; fail fast cleanly instead of hitting disabled fairplayd */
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
	if (st == 503) {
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
	if (st == 503) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_mescal_sigFromDataContract(self, _cmd, data, type, contract, error);
}

/* 4. -[AMSMescalFairPlay signData:error:] */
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
	if (st == 503 || objc_getAssociatedObject(self, kBareStandInKey) != nil) {
		if (error != NULL) {
			*error = sapd_unavailable_error(st, ec);
		}
		return nil;
	}
	return old_fp_signData(self, _cmd, data, error);
}

/*
 * 5. -[AMSMescalFairPlay initWithMescalType:error:] (iOS 16 exact selector: NSInteger type)
 *
 * CRITICAL under -fobjc-arc: Objective-C init-family methods consume self (+1) and return
 * an owned (+1) object. Both the original IMP pointer and replacement MUST carry
 * ns_consumed + ns_returns_retained so ARC does NOT autorelease the returned instance
 * (which otherwise causes double-release SIGSEGV in AutoreleasePoolPage::pop).
 */
typedef id (*fp_init_imp_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, NSError **)
    __attribute__((ns_returns_retained));

static fp_init_imp_t old_fp_initType;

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
	say("HOUJI-MESCAL: [%s] AMSMescalFairPlay initWithMescalType:%ld failed -> bare stand-in for sapd\n",
	    getprogname(), (long)type);
	id bare = class_createInstance(objc_getClass("AMSMescalFairPlay"), 0);
	if (bare != nil) {
		objc_setAssociatedObject(bare, kBareStandInKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return bare;
}

/* 6. -[AMSMescalFairPlay isComplete] */
static BOOL (*old_fp_isComplete)(id, SEL);

static BOOL
new_fp_isComplete(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

/* 7. Fast-fail Private Access Token (NSPPrivateAccessTokenFetcher) to avoid 30s promise hang */
static void (*old_pat_fetch)(id, SEL, dispatch_queue_t, id);
static _Atomic bool gPatHooked = false;

static const char *
block_signature(id block)
{
	struct {
		void *isa;
		int flags, reserved;
		void *invoke;
		struct {
			unsigned long reserved, size;
			void *rest[3];
		} *descriptor;
	} *b = (__bridge void *)block;

	if (block == nil || (b->flags & (1 << 30)) == 0 || b->descriptor == NULL) {
		return NULL;
	}
	return (const char *)b->descriptor->rest[(b->flags & (1 << 25)) != 0 ? 2 : 0];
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
	void (^done)(NSData *, NSError *) = handler;
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain" code:1 userInfo:@{
		NSLocalizedDescriptionKey: @"Private Access Tokens are not available on this device"
	}];
	dispatch_async(queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		done(nil, err);
	});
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
pat_image_added(const struct mach_header *header, intptr_t slide)
{
	(void)slide;
	if (atomic_load_explicit(&gPatHooked, memory_order_acquire) ||
	    header == NULL || header->magic != MH_MAGIC_64) {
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
	if (base != NULL && strcmp(base + 1, "NetworkServiceProxy") == 0) {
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

	Class clsSession = objc_getClass("AMSMescalSession");
	Class clsMescal = objc_getClass("AMSMescal");
	Class clsFP = objc_getClass("AMSMescalFairPlay");

	if (clsSession == Nil && clsMescal == Nil && clsFP == Nil) {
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

	if (clsFP != Nil) {
		Method mSign = class_getInstanceMethod(clsFP, sel_registerName("signData:error:"));
		if (mSign != NULL) {
			old_fp_signData = (id (*)(id, SEL, id, NSError **))method_getImplementation(mSign);
			method_setImplementation(mSign, (IMP)new_fp_signData);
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

	say("HOUJI-MESCAL: [%s] active (hooked=%d, sapd=%s)\n", prog ? prog : "?", hooked, SAPD_URL);
	_dyld_register_func_for_add_image(pat_image_added);
}
