#include <DriverKit/IOLib.h>
#include <DriverKit/IOMemoryDescriptor.h>
#include <PCIDriverKit/IOPCIDevice.h>
#include <os/log.h>
#include "ICudaDriver.h"
#include "adapter.h"
#include "core.h"
struct ICudaDriver_IVars { IOLock *lock; IOPCIDevice *pci; d0_core core; uint8_t barIndex; uint64_t barSize; bool opened; };
static int disable_bm(void *ctx) {
  auto p = static_cast<IOPCIDevice *>(ctx); uint16_t command = 0xffff;
  p->ConfigurationRead16(4, &command); if (command == 0xffff) return -1;
  p->ConfigurationWrite16(4, command & ~uint16_t(4));
  p->ConfigurationRead16(4, &command); return command == 0xffff || (command & 4) ? -1 : 0;
}
/* D0 has no DMA commands. Future DMA support must provide per-map completion accounting. */
static int no_dma(void *) { return 0; }
static int stop_locked(ICudaDriver_IVars *v, uint64_t generation) {
  d0_stop_ops ops = { disable_bm, no_dma, v->pci }; return d0_stop(&v->core, generation, &ops);
}
kern_return_t IMPL(ICudaDriver, Start) {
  kern_return_t r = Start(provider, SUPERDISPATCH); if (r != kIOReturnSuccess) return r;
  ivars = IONewZero(ICudaDriver_IVars, 1); if (!ivars) return kIOReturnNoMemory;
  ivars->lock = IOLockAlloc(); if (!ivars->lock) return kIOReturnNoMemory;
  ivars->pci = OSDynamicCast(IOPCIDevice, provider); if (!ivars->pci) return kIOReturnBadArgument;
  r = ivars->pci->Open(this, 0); if (r != kIOReturnSuccess) return r; ivars->opened = true;
  uint16_t command = 0xffff; ivars->pci->ConfigurationRead16(4, &command);
  if (command == 0xffff || (command & 4) || !(command & 2)) return kIOReturnNotReady;
  uint8_t kind = 0; r = ivars->pci->GetBARInfo(0, &ivars->barIndex, &ivars->barSize, &kind);
  if (r != kIOReturnSuccess || kind == kPCIBARTypeIO || !d0_bar_range(ivars->barSize, 0, 4)) return kIOReturnNotReady;
  d0_init(&ivars->core); return RegisterService();
}
kern_return_t IMPL(ICudaDriver, NewUserClient) {
  if (!ivars || !client || type != 0) return kIOReturnBadArgument;
  IOLockLock(ivars->lock);
  int ok = d0_open(&ivars->core);
  uint64_t generation = ivars->core.generation;
  IOLockUnlock(ivars->lock);
  if (ok) return kIOReturnExclusiveAccess;
  IOService *service = nullptr; kern_return_t r = Create(this, "UserClient", &service);
  IOUserClient *created = service ? OSDynamicCast(IOUserClient, service) : nullptr;
  IOLockLock(ivars->lock);
  bool current = d0_is_current(&ivars->core, generation);
  if ((r != kIOReturnSuccess || !created) && current) stop_locked(ivars, generation);
  d0_created(&ivars->core, generation);
  IOLockUnlock(ivars->lock);
  if (r != kIOReturnSuccess || !created || !current) {
    if (service) service->release();
    return r != kIOReturnSuccess ? r : kIOReturnNotReady;
  }
  *client = created; return kIOReturnSuccess;
}
kern_return_t IMPL(ICudaDriver, Stop) {
  if (ivars && ivars->lock) {
    IOLockLock(ivars->lock); d0_terminate(&ivars->core);
    if (ivars->opened && (ivars->core.state == D0_OPEN || ivars->core.state == D0_STOPPING)) {
      if (stop_locked(ivars, ivars->core.generation)) os_log(OS_LOG_DEFAULT, "D0 terminate: bus-master clear not verified");
    }
    if (ivars->opened) { ivars->pci->Close(this, 0); ivars->opened = false; }
    IOLockUnlock(ivars->lock);
  }
  return Stop(provider, SUPERDISPATCH);
}
void ICudaDriver::free() {
  if (ivars) {
    if (ivars->opened) ivars->pci->Close(this, 0);
    if (ivars->lock) IOLockFree(ivars->lock);
    IODelete(ivars, ICudaDriver_IVars, 1); ivars = nullptr;
  }
  super::free();
}
kern_return_t d0_client_attach(ICudaDriver *driver, uint64_t *generation) {
  auto v = driver->ivars; if (!v || !v->lock || !generation) return kIOReturnNotReady;
  IOLockLock(v->lock); bool ok = v->opened && !v->core.terminating && v->core.state == D0_OPEN;
  if (ok) *generation = v->core.generation;
  IOLockUnlock(v->lock); return ok ? kIOReturnSuccess : kIOReturnNotReady;
}
kern_return_t d0_client_stop(ICudaDriver *driver, uint64_t generation) {
  auto v = driver->ivars; if (!v || !v->lock) return kIOReturnNotReady;
  IOLockLock(v->lock);
  int r = 0;
  if (generation == v->core.generation && v->core.state != D0_READY && v->core.state != D0_DEAD)
    r = v->opened ? stop_locked(v, generation) : -1;
  IOLockUnlock(v->lock); return r ? kIOReturnError : kIOReturnSuccess;
}
kern_return_t d0_client_memory(ICudaDriver *driver, uint64_t generation, uint64_t type, uint64_t *options, IOMemoryDescriptor **memory) {
  auto v = driver->ivars; if (!v || !options || !memory || type != 0) return kIOReturnBadArgument;
  IOLockLock(v->lock); kern_return_t r = kIOReturnNotReady;
  if (d0_is_current(&v->core, generation) && v->opened) {
    r = v->pci->_CopyDeviceMemoryWithIndex(v->barIndex, memory, driver);
    if (r == kIOReturnSuccess) *options = kIOUserClientMemoryReadOnly;
  }
  IOLockUnlock(v->lock); return r;
}
kern_return_t d0_client_method(ICudaDriver *driver, uint64_t generation, uint64_t selector, IOUserClientMethodArguments *a) {
  auto v = driver->ivars; if (!v || !a) return kIOReturnBadArgument;
  IOLockLock(v->lock); kern_return_t r = kIOReturnBadArgument;
  int has_struct = a->structureInput || a->structureInputDescriptor || a->structureOutput || a->structureOutputDescriptor || a->structureOutputMaximumSize;
  if (!d0_validate_call(&v->core, generation, selector, a->scalarInputCount, a->scalarOutputCount, has_struct, a->completion != nullptr) && a->scalarOutput && v->opened && d0_bar_range(v->barSize, 0, 4)) {
    uint32_t value = 0xffffffff; v->pci->MemoryRead32(v->barIndex, 0, &value);
    if (value != 0xffffffff) { a->scalarOutput[0] = value; a->scalarOutputCount = 1; r = kIOReturnSuccess; } else r = kIOReturnNotResponding;
  }
  IOLockUnlock(v->lock); return r;
}
