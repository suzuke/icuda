/* Explicit opt-in only. This program has not been run on hardware. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
 const char *ok = getenv("ICUDA_D0_REAL_OK");
 if (!ok || strcmp(ok, "1")) { fputs("Refusing: set ICUDA_D0_REAL_OK=1 only with the owner present.\n", stderr); return 2; }
 CFMutableDictionaryRef match = IOServiceMatching("IOUserService");
 if (!match) return 1;
 CFDictionarySetValue(match, CFSTR("IOUserClass"), CFSTR("ICudaDriver"));
 io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
 if (!svc) { fputs("D0 service not found\n", stderr); return 1; }
 io_connect_t conn = IO_OBJECT_NULL; kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn); IOObjectRelease(svc);
 if (kr != KERN_SUCCESS) { fprintf(stderr, "IOServiceOpen: %#x\n", kr); return 1; }
 uint64_t chip = 0; uint32_t count = 1; kr = IOConnectCallScalarMethod(conn, 0, NULL, 0, &chip, &count);
 if (kr == KERN_SUCCESS && count == 1) printf("PMC_BOOT_0: %#llx\n", (unsigned long long)chip);
 else fprintf(stderr, "read: %#x, output count %u\n", kr, count);
 mach_vm_address_t addr = 0; mach_vm_size_t size = 0;
 if (kr == KERN_SUCCESS) { kr = IOConnectMapMemory64(conn, 0, mach_task_self(), &addr, &size, kIOMapAnywhere);
   if (kr == KERN_SUCCESS) { printf("BAR0 read-only mapping: %llu bytes\n", (unsigned long long)size); IOConnectUnmapMemory64(conn, 0, mach_task_self(), addr); }
   else fprintf(stderr, "map: %#x\n", kr);
 }
 IOServiceClose(conn); return kr == KERN_SUCCESS ? 0 : 1;
}
