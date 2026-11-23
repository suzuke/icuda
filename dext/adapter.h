#ifndef ICUDA_D0_ADAPTER_H
#define ICUDA_D0_ADAPTER_H
#include <DriverKit/IOService.h>
#include <DriverKit/IOUserClient.h>
class ICudaDriver;
kern_return_t d0_client_attach(ICudaDriver *driver, uint64_t *generation);
kern_return_t d0_client_stop(ICudaDriver *driver, uint64_t generation);
kern_return_t d0_client_memory(ICudaDriver *driver, uint64_t generation, uint64_t type, uint64_t *options, IOMemoryDescriptor **memory);
kern_return_t d0_client_method(ICudaDriver *driver, uint64_t generation, uint64_t selector, IOUserClientMethodArguments *args);
#endif
