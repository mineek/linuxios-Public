// Code signing inside the app. Security.framework has codesign's code on iOS,
// too, but does not declare it; LiveContainer showed that apps can use it.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include "native/sign.h"

typedef const void *Code, *Signer;
static OSStatus (*signer_create)(CFDictionaryRef, uint32_t, Signer *);
static OSStatus (*add_signature)(Signer, Code, uint32_t, CFErrorRef *);
static OSStatus (*code_create)(CFURLRef, uint32_t, CFDictionaryRef, Code *);
static CFStringRef *identity_key, *identifier_key;
static CFTypeRef identity;

static void find(void) {
    signer_create = dlsym(RTLD_DEFAULT, "SecCodeSignerCreate");
    add_signature = dlsym(RTLD_DEFAULT, "SecCodeSignerAddSignatureWithErrors");
    code_create = dlsym(RTLD_DEFAULT, "SecStaticCodeCreateWithPathAndAttributes");
    identity_key = dlsym(RTLD_DEFAULT, "kSecCodeSignerIdentity");
    identifier_key = dlsym(RTLD_DEFAULT, "kSecCodeSignerIdentifier");
}

bool sign_available(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find);
    return signer_create && add_signature && code_create && identity_key && identifier_key;
}

void sign_use_identity(CFTypeRef i) {
    if (i) CFRetain(i);
    if (identity) CFRelease(identity);
    identity = i;
}

bool sign_macho(const char *path, char *error, size_t error_size) {
    if (!sign_available()) { snprintf(error, error_size, "this system has no code signer"); return false; }
    CFTypeRef keys[] = {*identity_key, *identifier_key}, values[] = {identity ? identity : kCFNull, CFSTR("linuxios.guest")};
    CFDictionaryRef how = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *) path, strlen(path), false);
    Signer signer = NULL; Code code = NULL; CFErrorRef why = NULL;
    const char *step = "signer";
    OSStatus err = signer_create(how, 0, &signer);
    if (!err) { step = "file"; err = code_create(url, 0, none, &code); }
    if (!err) { step = "signature"; err = add_signature(signer, code, 0, &why); }
    if (err) {
        char text[300] = "";
        CFStringRef s = why ? CFErrorCopyDescription(why) : SecCopyErrorMessageString(err, NULL);
        if (s) { CFStringGetCString(s, text, sizeof text, kCFStringEncodingUTF8); CFRelease(s); }
        snprintf(error, error_size, "signing failed (%s, %d): %s", step, (int) err, text);
    }
    if (why) CFRelease(why);
    if (code) CFRelease(code);
    if (signer) CFRelease(signer);
    CFRelease(url); CFRelease(none); CFRelease(how);
    return !err;
}
