#ifndef SIGN_H
#define SIGN_H
#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
// A SecIdentityRef; NULL signs ad hoc, which only macOS accepts.
void sign_use_identity(CFTypeRef identity);
bool sign_available(void);
// Sign a Mach-O file in place. A late_signer.
bool sign_macho(const char *path, char *error, size_t error_size);
#endif
