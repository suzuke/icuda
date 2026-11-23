#include <DriverKit/IOLib.h>
#include <os/log.h>
#include "ICudaClient.h"
#include "ICudaDriver.h"
#include "adapter.h"
struct ICudaClient_IVars { ICudaDriver *driver; uint64_t generation; };
kern_return_t IMPL(ICudaClient, Start) {
  kern_return_t r = Start(provider, SUPERDISPATCH); if (r != kIOReturnSuccess) return r;
  ivars = IONewZero(ICudaClient_IVars, 1); if (!ivars) return kIOReturnNoMemory;
  ivars->driver = OSDynamicCast(ICudaDriver, provider);
  if (!ivars->driver || d0_client_attach(ivars->driver, &ivars->generation) != kIOReturnSuccess) {
    IODelete(ivars, ICudaClient_IVars, 1); ivars = nullptr; return kIOReturnNotReady;
  }
  ivars->driver->retain(); return kIOReturnSuccess;
}
kern_return_t IMPL(ICudaClient, Stop) {
  kern_return_t r = kIOReturnSuccess;
  if (ivars && ivars->driver) r = d0_client_stop(ivars->driver, ivars->generation);
  if (r != kIOReturnSuccess) os_log(OS_LOG_DEFAULT, "D0 client stop: bus-master clear not verified");
  kern_return_t parent = Stop(provider, SUPERDISPATCH);
  return r != kIOReturnSuccess ? r : parent;
}
void ICudaClient::free() {
  if (ivars) {
    if (ivars->driver) ivars->driver->release();
    IODelete(ivars, ICudaClient_IVars, 1); ivars = nullptr;
  }
  super::free();
}
kern_return_t IMPL(ICudaClient, CopyClientMemoryForType) {
  if (!ivars || !ivars->driver) return kIOReturnNotReady;
  return d0_client_memory(ivars->driver, ivars->generation, type, options, memory);
}
kern_return_t ICudaClient::ExternalMethod(uint64_t selector, IOUserClientMethodArguments *arguments,
    const IOUserClientMethodDispatch *, OSObject *, void *) {
  if (!ivars || !ivars->driver) return kIOReturnNotReady;
  return d0_client_method(ivars->driver, ivars->generation, selector, arguments);
}
