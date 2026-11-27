// Ported from macuda 4dfe821 cuda-shim/libtinynv/src/nv_structs.h.


#ifndef TINYNV_NV_STRUCTS_H
#define TINYNV_NV_STRUCTS_H
// These are NVIDIA's, from open-gpu-kernel-modules at the pinned commit. They are re-declared here rather than included.
#include <stdint.h>
#include <stddef.h>

#define TINYNV_AT(t, f, n) _Static_assert(offsetof(t, f) == (n), #t "." #f " is not where the oracle puts it")
#define TINYNV_SIZE(t, n) _Static_assert(sizeof(t) == (n), #t " is not the size the oracle gives it")


#define TINYNV_GSP_DMA_TARGET_COHERENT_SYSTEM 1

#define TINYNV_NVDM_TYPE_COT 0x14


#pragma pack(push, 1)
typedef struct {
  uint16_t version, size;
  uint64_t gspFmcSysmemOffset, frtsSysmemOffset;
  uint32_t frtsSysmemSize;
  uint64_t frtsVidmemOffset;
  uint32_t frtsVidmemSize;
  uint32_t hash384[12], publicKey[96], signature[96];
  uint64_t gspBootArgsSysmemOffset;
} tinynv_cot_payload_t;
#pragma pack(pop)
TINYNV_SIZE(tinynv_cot_payload_t, 860);
TINYNV_AT(tinynv_cot_payload_t, gspFmcSysmemOffset, 4);
TINYNV_AT(tinynv_cot_payload_t, frtsVidmemOffset, 24);
TINYNV_AT(tinynv_cot_payload_t, hash384, 36);
TINYNV_AT(tinynv_cot_payload_t, publicKey, 84);
TINYNV_AT(tinynv_cot_payload_t, signature, 468);
TINYNV_AT(tinynv_cot_payload_t, gspBootArgsSysmemOffset, 852);


typedef struct { uint32_t regkeys; } tinynv_gsp_fmc_init_params_t;

typedef struct {
  uint32_t target;
  uint32_t gspRmDescSize;
  uint64_t gspRmDescOffset;
  uint64_t wprCarveoutOffset;
  uint32_t wprCarveoutSize;
  uint8_t bIsGspRmBoot;
  uint8_t _pad[3];
} tinynv_gsp_acr_boot_params_t;
TINYNV_SIZE(tinynv_gsp_acr_boot_params_t, 32);
TINYNV_AT(tinynv_gsp_acr_boot_params_t, gspRmDescOffset, 8);
TINYNV_AT(tinynv_gsp_acr_boot_params_t, bIsGspRmBoot, 28);

typedef struct { uint32_t target; uint32_t _pad; uint64_t bootArgsOffset; } tinynv_gsp_rm_params_t;
TINYNV_SIZE(tinynv_gsp_rm_params_t, 16);
TINYNV_AT(tinynv_gsp_rm_params_t, bootArgsOffset, 8);

typedef struct { uint32_t target; uint32_t _pad; uint64_t payloadBufferOffset; uint32_t payloadBufferSize; uint32_t _pad2; }
  tinynv_gsp_spdm_params_t;
TINYNV_SIZE(tinynv_gsp_spdm_params_t, 24);

typedef struct {
  tinynv_gsp_fmc_init_params_t initParams;
  uint32_t _pad;
  tinynv_gsp_acr_boot_params_t bootGspRmParams;
  tinynv_gsp_rm_params_t gspRmParams;
  tinynv_gsp_spdm_params_t gspSpdmParams;
} tinynv_gsp_fmc_boot_params_t;
TINYNV_SIZE(tinynv_gsp_fmc_boot_params_t, 80);
TINYNV_AT(tinynv_gsp_fmc_boot_params_t, bootGspRmParams, 8);
TINYNV_AT(tinynv_gsp_fmc_boot_params_t, gspRmParams, 40);
TINYNV_AT(tinynv_gsp_fmc_boot_params_t, gspSpdmParams, 56);


#define TINYNV_GSP_FW_WPR_META_MAGIC 0xdc3aae21371a60b3ull
#define TINYNV_GSP_FW_WPR_META_REVISION 1
typedef struct {
  uint64_t magic, revision;
  uint64_t sysmemAddrOfRadix3Elf, sizeOfRadix3Elf;
  uint64_t sysmemAddrOfBootloader, sizeOfBootloader;
  uint64_t bootloaderCodeOffset, bootloaderDataOffset, bootloaderManifestOffset;
  uint64_t sysmemAddrOfSignature, sizeOfSignature;
  uint64_t gspFwRsvdStart;
  uint64_t nonWprHeapOffset, nonWprHeapSize;
  uint64_t gspFwWprStart;
  uint64_t gspFwHeapOffset, gspFwHeapSize;
  uint64_t gspFwOffset;
  uint64_t bootBinOffset;
  uint64_t frtsOffset, frtsSize;
  uint64_t gspFwWprEnd, fbSize;
  uint64_t vgaWorkspaceOffset, vgaWorkspaceSize;
  uint64_t bootCount;
  uint64_t partitionRpcAddr;
  uint16_t partitionRpcRequestOffset, partitionRpcReplyOffset;
  uint32_t elfCodeOffset, elfDataOffset, elfCodeSize, elfDataSize, lsUcodeVersion;
  uint8_t gspFwHeapVfPartitionCount, flags;
  uint16_t padding;
  uint32_t pmuReservedSize;
  uint64_t verified;
} tinynv_wpr_meta_t;
TINYNV_SIZE(tinynv_wpr_meta_t, 256);
TINYNV_AT(tinynv_wpr_meta_t, sysmemAddrOfRadix3Elf, 16);
TINYNV_AT(tinynv_wpr_meta_t, sysmemAddrOfBootloader, 32);
TINYNV_AT(tinynv_wpr_meta_t, bootloaderCodeOffset, 48);
TINYNV_AT(tinynv_wpr_meta_t, sysmemAddrOfSignature, 72);
TINYNV_AT(tinynv_wpr_meta_t, nonWprHeapSize, 104);
TINYNV_AT(tinynv_wpr_meta_t, gspFwHeapSize, 128);
TINYNV_AT(tinynv_wpr_meta_t, frtsSize, 160);
TINYNV_AT(tinynv_wpr_meta_t, vgaWorkspaceSize, 192);
TINYNV_AT(tinynv_wpr_meta_t, pmuReservedSize, 244);
TINYNV_AT(tinynv_wpr_meta_t, verified, 248);


typedef struct {
  uint32_t version, size, msgSize, msgCount, writePtr, flags, rxHdrOff, entryOff;
} tinynv_msgq_tx_header_t;
TINYNV_SIZE(tinynv_msgq_tx_header_t, 32);
TINYNV_AT(tinynv_msgq_tx_header_t, writePtr, 16);
TINYNV_AT(tinynv_msgq_tx_header_t, entryOff, 28);

typedef struct {
  uint64_t sharedMemPhysAddr;
  uint32_t pageTableEntryCount, _pad;
  uint64_t cmdQueueOffset, statQueueOffset;
} tinynv_msgq_init_args_t;
TINYNV_SIZE(tinynv_msgq_init_args_t, 32);
TINYNV_AT(tinynv_msgq_init_args_t, cmdQueueOffset, 16);

typedef struct {
  tinynv_msgq_init_args_t messageQueueInitArguments;
  uint8_t srInitArguments[12];
  uint32_t gpuInstance;
  uint8_t bDmemStack, _pad[7];
  uint64_t profilerArgs[2];
} tinynv_gsp_args_cached_t;
TINYNV_SIZE(tinynv_gsp_args_cached_t, 72);
TINYNV_AT(tinynv_gsp_args_cached_t, gpuInstance, 44);
TINYNV_AT(tinynv_gsp_args_cached_t, bDmemStack, 48);
TINYNV_AT(tinynv_gsp_args_cached_t, profilerArgs, 56);


#define TINYNV_LIBOS_MEMORY_REGION_CONTIGUOUS 1
#define TINYNV_LIBOS_MEMORY_REGION_LOC_SYSMEM 1
#define TINYNV_LIBOS_MEMORY_REGION_RADIX_PAGE_LOG2 12
typedef struct {
  uint64_t id8, pa, size;
  uint8_t kind, loc, _pad[6];
} tinynv_libos_region_t;
TINYNV_SIZE(tinynv_libos_region_t, 32);
TINYNV_AT(tinynv_libos_region_t, pa, 8);
TINYNV_AT(tinynv_libos_region_t, kind, 24);
TINYNV_AT(tinynv_libos_region_t, loc, 25);


#define TINYNV_MSG_SIGNATURE_VALID 0x43505256u
#define TINYNV_MSG_RESULT_PENDING 0xffffffffu
#define TINYNV_MSG_HEADER_VERSION (3u << 24)

#define TINYNV_MSG_FUNCTION_CONTINUATION_RECORD 71
#define TINYNV_MSG_FUNCTION_GSP_SET_SYSTEM_INFO 72
#define TINYNV_MSG_FUNCTION_SET_REGISTRY 73
#define TINYNV_MSG_FUNCTION_UNLOADING_GUEST_DRIVER 47
#define TINYNV_MSG_EVENT_GSP_INIT_DONE 4097
#define TINYNV_MSG_EVENT_GSP_RUN_CPU_SEQUENCER 4098
#define TINYNV_MSG_EVENT_MMU_FAULT_QUEUED 4101
#define TINYNV_MSG_EVENT_OS_ERROR_LOG 4102

typedef struct {
  uint8_t authTagBuffer[16], aadBuffer[16];
  uint32_t checkSum, seqNum, elemCount, padding;
} tinynv_msg_element_t;
TINYNV_SIZE(tinynv_msg_element_t, 48);
TINYNV_AT(tinynv_msg_element_t, checkSum, 32);
TINYNV_AT(tinynv_msg_element_t, seqNum, 36);
TINYNV_AT(tinynv_msg_element_t, elemCount, 40);

typedef struct {
  uint32_t header_version, signature, length, function, rpc_result, rpc_result_private, sequence, u;
} tinynv_msg_header_t;
TINYNV_SIZE(tinynv_msg_header_t, 32);
TINYNV_AT(tinynv_msg_header_t, length, 8);
TINYNV_AT(tinynv_msg_header_t, function, 12);
TINYNV_AT(tinynv_msg_header_t, rpc_result, 16);


typedef struct {
  uint64_t gpuPhysAddr, gpuPhysFbAddr, gpuPhysInstAddr, gpuPhysIoAddr;
  uint64_t nvDomainBusDeviceFunc;
  uint64_t _hole40[4];
  uint64_t maxUserVa;
  uint32_t pciConfigMirrorBase, pciConfigMirrorSize;
  uint32_t PCIDeviceID, PCISubDeviceID, PCIRevisionID;
  uint8_t _hole100[840 - 100];
  uint8_t bIsPassthru;
  uint8_t _hole841[928 - 841];
} tinynv_gsp_system_info_t;
TINYNV_SIZE(tinynv_gsp_system_info_t, 928);
TINYNV_AT(tinynv_gsp_system_info_t, nvDomainBusDeviceFunc, 32);
TINYNV_AT(tinynv_gsp_system_info_t, maxUserVa, 72);
TINYNV_AT(tinynv_gsp_system_info_t, pciConfigMirrorBase, 80);
TINYNV_AT(tinynv_gsp_system_info_t, PCIDeviceID, 88);
TINYNV_AT(tinynv_gsp_system_info_t, PCIRevisionID, 96);
TINYNV_AT(tinynv_gsp_system_info_t, bIsPassthru, 840);


#define TINYNV_REGISTRY_TYPE_DWORD 1
typedef struct { uint32_t size, numEntries; } tinynv_registry_table_t;
TINYNV_SIZE(tinynv_registry_table_t, 8);
typedef struct { uint32_t nameOffset; uint8_t type, _pad[3]; uint32_t data, length; } tinynv_registry_entry_t;
TINYNV_SIZE(tinynv_registry_entry_t, 16);
TINYNV_AT(tinynv_registry_entry_t, type, 4);
TINYNV_AT(tinynv_registry_entry_t, data, 8);
TINYNV_AT(tinynv_registry_entry_t, length, 12);


typedef struct { uint8_t bInPMTransition, bGc6Entering, _pad[2]; uint32_t newLevel; } tinynv_unloading_guest_driver_t;
TINYNV_SIZE(tinynv_unloading_guest_driver_t, 8);
TINYNV_AT(tinynv_unloading_guest_driver_t, bGc6Entering, 1);
TINYNV_AT(tinynv_unloading_guest_driver_t, newLevel, 4);


#define TINYNV_RM_PRIV_ROOT 0xc1e00004u
#define TINYNV_RM_FIRST_HANDLE 0xcf000000u

#define TINYNV_MSG_FUNCTION_GSP_RM_CONTROL 76
#define TINYNV_MSG_FUNCTION_GSP_RM_ALLOC 103

#define TINYNV_CLASS_ROOT 0x0
#define TINYNV_CLASS_DEVICE 0x80
#define TINYNV_CLASS_SUBDEVICE 0x2080
#define TINYNV_CLASS_VASPACE 0x90f1


// Transcribed from class/cl00de.h in the pinned tree.
#define TINYNV_CLASS_USER_SHARED_DATA 0x00de


#define TINYNV_RUSD_POLL_CLOCK   0x1
#define TINYNV_RUSD_POLL_PERF    0x2
#define TINYNV_RUSD_POLL_MEMORY  0x4
#define TINYNV_RUSD_POLL_POWER   0x8
#define TINYNV_RUSD_POLL_THERMAL 0x10
#define TINYNV_RUSD_POLL_PCI     0x20


#define TINYNV_CTRL_GET_GSP_RM_FREE_HEAP 0x20800aeb
typedef struct { uint64_t freeHeapSize; } tinynv_gsp_free_heap_t;
TINYNV_SIZE(tinynv_gsp_free_heap_t, 8);

#define TINYNV_CTRL_INIT_USER_SHARED_DATA 0x20800afe
#define TINYNV_CTRL_USER_SHARED_DATA_POLL 0x20800aff
typedef struct { uint64_t physAddr; } tinynv_rusd_init_t;
typedef struct { uint64_t polledDataMask; uint32_t pollFrequencyMs; } tinynv_rusd_poll_t;
typedef struct { uint64_t polledDataMask; } tinynv_rusd_alloc_t;


#define TINYNV_RUSD_TS_INVALID  0ull
#define TINYNV_RUSD_TS_WRITING  0xffffffffffffffffull
#define TINYNV_RUSD_SEQ_START   0xff00000000000000ull

typedef struct { uint64_t ts; uint32_t bar1Size, bar1AvailSize; } tinynv_rusd_bar1_t;
typedef struct { uint64_t ts; uint64_t totalPmaMemory, freePmaMemory; } tinynv_rusd_pma_t;
typedef struct { uint64_t ts; uint32_t shadowErrContVal; } tinynv_rusd_errcont_t;
typedef struct { uint64_t ts; uint8_t bCtxswLoggingEnabled; } tinynv_rusd_gr_t;
typedef struct { uint64_t ts; uint32_t targetClkMHz[4]; } tinynv_rusd_clk_t;
typedef struct { uint64_t ts; uint32_t reasonMask; } tinynv_rusd_throttle_t;
typedef struct { uint32_t clkPercentBusy, samplingPeriodUs; } tinynv_rusd_engutil_t;
typedef struct { uint64_t ts; uint32_t gpuPercentBusy, memoryPercentBusy; tinynv_rusd_engutil_t engUtil[4]; }
  tinynv_rusd_util_t;
typedef struct { uint64_t ts; uint32_t currentPstate; } tinynv_rusd_pstate_t;
typedef struct { uint64_t correctedVolatile, correctedAggregate, uncorrectedVolatile, uncorrectedAggregate; }
  tinynv_rusd_memerr_t;
typedef struct { uint64_t ts; tinynv_rusd_memerr_t count[3]; } tinynv_rusd_ecc_t;
typedef struct { uint64_t ts; uint32_t requestedmW, enforcedmW; } tinynv_rusd_powerlimit_t;

typedef struct { uint64_t ts; int32_t temperature; } tinynv_rusd_temp_t;
typedef struct { uint32_t histogramMax, histogramHigh, histogramPartial, histogramLow, histogramNone,
                 correctableRows, uncorrectableRows; uint8_t isPending, hasFailureOccurred; } tinynv_rusd_remapinfo_t;
typedef struct { uint64_t ts; tinynv_rusd_remapinfo_t info; } tinynv_rusd_remap_t;
typedef struct { uint64_t ts; uint32_t averageGpuPower, averageModulePower, averageMemoryPower; } tinynv_rusd_avgpwr_t;
typedef struct { uint64_t ts; uint32_t instGpuPower, instModulePower, instCpuPower; } tinynv_rusd_instpwr_t;
typedef struct { uint64_t ts; uint32_t data[9]; } tinynv_rusd_pcie_t;

typedef struct {
  tinynv_rusd_bar1_t bar1MemoryInfo;
  tinynv_rusd_pma_t pmaMemoryInfo;
  tinynv_rusd_errcont_t shadowErrCont;
  tinynv_rusd_gr_t grInfo;
  tinynv_rusd_clk_t clkPublicDomainInfos;
  tinynv_rusd_throttle_t clkThrottleReason;
  tinynv_rusd_util_t perfDevUtil;
  tinynv_rusd_ecc_t memEcc;
  tinynv_rusd_pstate_t perfCurrentPstate;
  tinynv_rusd_powerlimit_t powerLimitGpu;
  tinynv_rusd_temp_t temperatures[2];
  tinynv_rusd_remap_t memRowRemap;
  tinynv_rusd_avgpwr_t avgPowerUsage;
  tinynv_rusd_instpwr_t instPowerUsage;
  tinynv_rusd_pcie_t pciBusData;
} tinynv_rusd_t;

typedef struct { uint32_t hClient, hParent, hObject, hClass, status, paramsSize, flags, reserved; } tinynv_rpc_rm_alloc_t;
TINYNV_SIZE(tinynv_rpc_rm_alloc_t, 32);
TINYNV_AT(tinynv_rpc_rm_alloc_t, hObject, 8);
TINYNV_AT(tinynv_rpc_rm_alloc_t, paramsSize, 20);

typedef struct { uint32_t hClient, hObject, cmd, status, paramsSize, flags; } tinynv_rpc_rm_control_t;
TINYNV_SIZE(tinynv_rpc_rm_control_t, 24);
TINYNV_AT(tinynv_rpc_rm_control_t, cmd, 8);
TINYNV_AT(tinynv_rpc_rm_control_t, paramsSize, 16);

typedef struct { uint32_t hClient, processID; char processName[100]; uint32_t _pad; uint64_t pOsPidInfo; } tinynv_nv0000_alloc_t;
TINYNV_SIZE(tinynv_nv0000_alloc_t, 120);
TINYNV_AT(tinynv_nv0000_alloc_t, processName, 8);
TINYNV_AT(tinynv_nv0000_alloc_t, pOsPidInfo, 112);

typedef struct {
  uint32_t deviceId, hClientShare, hTargetClient, hTargetDevice, flags, _pad;
  uint64_t vaSpaceSize, vaStartInternal, vaLimitInternal;
  uint32_t vaMode, _pad2;
} tinynv_nv0080_alloc_t;
TINYNV_SIZE(tinynv_nv0080_alloc_t, 56);
TINYNV_AT(tinynv_nv0080_alloc_t, hClientShare, 4);
TINYNV_AT(tinynv_nv0080_alloc_t, vaSpaceSize, 24);
TINYNV_AT(tinynv_nv0080_alloc_t, vaMode, 48);

typedef struct { uint32_t subDeviceId; } tinynv_nv2080_alloc_t;
TINYNV_SIZE(tinynv_nv2080_alloc_t, 4);

typedef struct {
  uint32_t index, flags;
  uint64_t vaSize, vaStartInternal, vaLimitInternal;
  uint32_t bigPageSize, _pad;
  uint64_t vaBase;
} tinynv_vaspace_alloc_t;
TINYNV_SIZE(tinynv_vaspace_alloc_t, 48);
TINYNV_AT(tinynv_vaspace_alloc_t, vaSize, 8);
TINYNV_AT(tinynv_vaspace_alloc_t, bigPageSize, 32);
TINYNV_AT(tinynv_vaspace_alloc_t, vaBase, 40);


#define TINYNV_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE 0x20801112u
#define TINYNV_FIFO_DEVICE_ENTRIES 32
#define TINYNV_FIFO_ENGINE_DATA 16
typedef struct {
  uint32_t engineData[TINYNV_FIFO_ENGINE_DATA];
  uint32_t pbdmaIds[2], pbdmaFaultIds[2], numPbdmas;
  char engineName[16];
} tinynv_fifo_device_entry_t;
TINYNV_SIZE(tinynv_fifo_device_entry_t, 100);
TINYNV_AT(tinynv_fifo_device_entry_t, pbdmaIds, 64);
TINYNV_AT(tinynv_fifo_device_entry_t, numPbdmas, 80);
TINYNV_AT(tinynv_fifo_device_entry_t, engineName, 84);

typedef struct {
  uint32_t baseIndex, numEntries;
  uint8_t bMore, _pad[3];
  tinynv_fifo_device_entry_t entries[TINYNV_FIFO_DEVICE_ENTRIES];
} tinynv_fifo_device_info_t;
TINYNV_SIZE(tinynv_fifo_device_info_t, 3212);
TINYNV_AT(tinynv_fifo_device_info_t, entries, 12);


#define TINYNV_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES 0x90f10106u
#define TINYNV_MAX_PDE_LEVELS 6
typedef struct { uint64_t physAddress, size; uint32_t aperture; uint8_t pageShift, _pad[3]; } tinynv_pde_level_t;
TINYNV_SIZE(tinynv_pde_level_t, 24);
TINYNV_AT(tinynv_pde_level_t, aperture, 16);
TINYNV_AT(tinynv_pde_level_t, pageShift, 20);

typedef struct {
  uint32_t hSubDevice, subDeviceId;
  uint64_t pageSize, virtAddrLo, virtAddrHi;
  uint32_t numLevelsToCopy, _pad;
  tinynv_pde_level_t levels[TINYNV_MAX_PDE_LEVELS];
} tinynv_copy_pdes_t;
TINYNV_SIZE(tinynv_copy_pdes_t, 184);
TINYNV_AT(tinynv_copy_pdes_t, pageSize, 8);
TINYNV_AT(tinynv_copy_pdes_t, numLevelsToCopy, 32);
TINYNV_AT(tinynv_copy_pdes_t, levels, 40);


#define TINYNV_CLASS_GPFIFO_AMPERE      0xc56f
#define TINYNV_CLASS_COMPUTE_AMPERE     0xc7c0
#define TINYNV_CLASS_DMA_COPY_AMPERE    0xc7b5
#define TINYNV_CLASS_COMPUTE_ADA        0xc9c0

#define TINYNV_CLASS_COMPUTE_BLACKWELL_A 0xcdc0
#define TINYNV_CLASS_GPFIFO_BLACKWELL   0xc96f
#define TINYNV_CLASS_COMPUTE_BLACKWELL  0xcec0
#define TINYNV_CLASS_DMA_COPY_BLACKWELL 0xcab5


#define TINYNV_DMA_COPY_PARAMS_VERSION_1 1
typedef struct { uint32_t version, engineType; } tinynv_dma_copy_alloc_t;
TINYNV_SIZE(tinynv_dma_copy_alloc_t, 8);

typedef struct { uint64_t base, size; uint32_t addressSpace, cacheAttrib; } tinynv_memory_desc_t;
TINYNV_SIZE(tinynv_memory_desc_t, 24);
TINYNV_AT(tinynv_memory_desc_t, addressSpace, 16);

typedef struct {
  uint32_t hObjectError, hObjectBuffer;
  uint64_t gpFifoOffset;
  uint32_t gpFifoEntries, flags, hContextShare, hVASpace;
  uint32_t hUserdMemory[8];
  uint64_t userdOffset[8];
  uint32_t engineType, cid, subDeviceId, hObjectEccError;
  tinynv_memory_desc_t instanceMem, userdMem, ramfcMem, mthdbufMem;
  uint32_t hPhysChannelGroup, internalFlags;
  tinynv_memory_desc_t errorNotifierMem, eccErrorNotifierMem;
  uint32_t ProcessID, SubProcessID;
  uint8_t encryptIv[12], decryptIv[12], hmacNonce[32];
  uint32_t tpcConfigID;
  uint32_t _pad;
} tinynv_gpfifo_alloc_t;
TINYNV_SIZE(tinynv_gpfifo_alloc_t, 368);
TINYNV_AT(tinynv_gpfifo_alloc_t, gpFifoOffset, 8);
TINYNV_AT(tinynv_gpfifo_alloc_t, hVASpace, 28);
TINYNV_AT(tinynv_gpfifo_alloc_t, hUserdMemory, 32);
TINYNV_AT(tinynv_gpfifo_alloc_t, userdOffset, 64);
TINYNV_AT(tinynv_gpfifo_alloc_t, engineType, 128);
TINYNV_AT(tinynv_gpfifo_alloc_t, instanceMem, 144);
TINYNV_AT(tinynv_gpfifo_alloc_t, userdMem, 168);
TINYNV_AT(tinynv_gpfifo_alloc_t, ramfcMem, 192);
TINYNV_AT(tinynv_gpfifo_alloc_t, mthdbufMem, 216);
TINYNV_AT(tinynv_gpfifo_alloc_t, internalFlags, 244);
TINYNV_AT(tinynv_gpfifo_alloc_t, errorNotifierMem, 248);
TINYNV_AT(tinynv_gpfifo_alloc_t, ProcessID, 296);
TINYNV_AT(tinynv_gpfifo_alloc_t, tpcConfigID, 360);


#define TINYNV_CTRL_CMD_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO 0x20800a32u
#define TINYNV_CTRL_CMD_GPU_PROMOTE_CTX 0x2080012bu
#define TINYNV_GR_CTX_BUFFERS 26

typedef struct { uint32_t size, alignment; } tinynv_ctx_buffer_info_t;
TINYNV_SIZE(tinynv_ctx_buffer_info_t, 8);
typedef struct { tinynv_ctx_buffer_info_t engine[TINYNV_GR_CTX_BUFFERS]; } tinynv_gr_ctx_sizes_t;
TINYNV_SIZE(tinynv_gr_ctx_sizes_t, 208);
typedef struct { tinynv_gr_ctx_sizes_t engineContextBuffersInfo[8]; } tinynv_kgr_ctx_info_t;
TINYNV_SIZE(tinynv_kgr_ctx_info_t, 1664);

typedef struct {
  uint64_t gpuPhysAddr, gpuVirtAddr, size;
  uint32_t physAttr;
  uint16_t bufferId;
  uint8_t bInitialize, bNonmapped;
} tinynv_promote_entry_t;
TINYNV_SIZE(tinynv_promote_entry_t, 32);
TINYNV_AT(tinynv_promote_entry_t, physAttr, 24);
TINYNV_AT(tinynv_promote_entry_t, bufferId, 28);
TINYNV_AT(tinynv_promote_entry_t, bInitialize, 30);
TINYNV_AT(tinynv_promote_entry_t, bNonmapped, 31);

#define TINYNV_MAX_PROMOTE_ENTRIES 16
typedef struct {
  uint32_t engineType, hClient, ChID, hChanClient, hObject, hVirtMemory;
  uint64_t virtAddress, size;
  uint32_t entryCount, _pad;
  tinynv_promote_entry_t promoteEntry[TINYNV_MAX_PROMOTE_ENTRIES];
} tinynv_promote_ctx_t;
TINYNV_SIZE(tinynv_promote_ctx_t, 560);
TINYNV_AT(tinynv_promote_ctx_t, virtAddress, 24);
TINYNV_AT(tinynv_promote_ctx_t, entryCount, 40);
TINYNV_AT(tinynv_promote_ctx_t, promoteEntry, 48);


#define TINYNV_RM_USER_ROOT 0xc1000000u
#define TINYNV_CLASS_MEMORY_VIRTUAL 0x70
#define TINYNV_CLASS_CHANNEL_GROUP 0xa06c
#define TINYNV_CLASS_CONTEXT_SHARE 0x9067

#define TINYNV_CTRL_CMD_PERF_BOOST 0x2080200au
#define TINYNV_PERF_BOOST_CUDA_YES 1
#define TINYNV_PERF_BOOST_CUDA_PRIORITY_HIGH 1
#define TINYNV_PERF_BOOST_CMD_BOOST_TO_MAX 2

#define TINYNV_VASPACE_FLAGS_ENABLE_PAGE_FAULTING 64
#define TINYNV_VASPACE_FLAGS_IS_EXTERNALLY_OWNED 8
#define TINYNV_CTXSHARE_FLAGS_SUBCONTEXT_SYNC  0
#define TINYNV_CTXSHARE_FLAGS_SUBCONTEXT_ASYNC 1
#define TINYNV_ENGINE_TYPE_GRAPHICS 1

typedef struct { uint64_t offset, limit; uint32_t hVASpace, _pad; } tinynv_memory_virtual_alloc_t;
TINYNV_SIZE(tinynv_memory_virtual_alloc_t, 24);
TINYNV_AT(tinynv_memory_virtual_alloc_t, limit, 8);
TINYNV_AT(tinynv_memory_virtual_alloc_t, hVASpace, 16);


// The four PCF encodings this driver writes into a leaf page-table entry, from NVIDIA's dev_mmu.h
#define TINYNV_PCF_RW_CACHED   0x0u
#define TINYNV_PCF_RW_UNCACHED 0x1u


typedef struct { uint32_t flags, duration; } tinynv_perf_boost_t;
TINYNV_SIZE(tinynv_perf_boost_t, 8);


#define TINYNV_CTRL_CMD_SET_TIMESLICE 0xa06c0103u
typedef struct { uint64_t timesliceUs; } tinynv_timeslice_t;
TINYNV_SIZE(tinynv_timeslice_t, 8);

typedef struct {
  uint32_t hObjectError, hObjectEccError, hVASpace, engineType;
  uint8_t bIsCallingContextVgpuPlugin, _pad[3];
} tinynv_channel_group_alloc_t;
TINYNV_SIZE(tinynv_channel_group_alloc_t, 20);
TINYNV_AT(tinynv_channel_group_alloc_t, engineType, 12);

typedef struct { uint32_t hVASpace, flags, subctxId; } tinynv_ctxshare_alloc_t;
TINYNV_SIZE(tinynv_ctxshare_alloc_t, 12);


#define TINYNV_MSG_FUNCTION_SET_PAGE_DIRECTORY 54
typedef struct {
  uint64_t physAddress;
  uint32_t numEntries, flags, hVASpace, chId, subDeviceId, pasid;
} tinynv_set_page_directory_params_t;
TINYNV_SIZE(tinynv_set_page_directory_params_t, 32);
TINYNV_AT(tinynv_set_page_directory_params_t, hVASpace, 16);
TINYNV_AT(tinynv_set_page_directory_params_t, pasid, 28);

typedef struct {
  uint32_t hClient, hDevice, pasid, _pad;
  tinynv_set_page_directory_params_t params;
} tinynv_set_page_directory_t;
TINYNV_SIZE(tinynv_set_page_directory_t, 48);
TINYNV_AT(tinynv_set_page_directory_t, params, 16);


#define TINYNV_CTRL_CMD_STATIC_KGR_GET_INFO 0x20800a2au
#define TINYNV_GR_INFO_COUNT 58
#define TINYNV_GR_INFO_NUM_TPCS 9
#define TINYNV_GR_INFO_NUM_GPCS 20
#define TINYNV_GR_INFO_NUM_TPC_PER_GPC 23
#define TINYNV_GR_INFO_NUM_SM_PER_TPC 32
#define TINYNV_GR_INFO_MAX_WARPS_PER_SM 13
#define TINYNV_GR_INFO_SM_VERSION 12

typedef struct { uint32_t index, data; } tinynv_gr_info_t;
TINYNV_SIZE(tinynv_gr_info_t, 8);
typedef struct { tinynv_gr_info_t infoList[TINYNV_GR_INFO_COUNT]; } tinynv_gr_engine_info_t;
TINYNV_SIZE(tinynv_gr_engine_info_t, 464);
typedef struct { tinynv_gr_engine_info_t engineInfo[8]; } tinynv_gr_static_info_t;
TINYNV_SIZE(tinynv_gr_static_info_t, 3712);


#define TINYNV_CLASS_DEBUGGER 0x83de
#define TINYNV_CTRL_CMD_GET_WORK_SUBMIT_TOKEN 0xc36f0108u
#define TINYNV_CTRL_CMD_GPFIFO_SCHEDULE 0xa06c0101u

typedef struct { uint32_t hDebuggerClient_Obsolete, hAppClient, hClass3dObject; } tinynv_debugger_alloc_t;
TINYNV_SIZE(tinynv_debugger_alloc_t, 12);
typedef struct { uint32_t workSubmitToken; } tinynv_work_submit_token_t;
TINYNV_SIZE(tinynv_work_submit_token_t, 4);
typedef struct { uint8_t bEnable, bSkipSubmit; } tinynv_gpfifo_schedule_t;
TINYNV_SIZE(tinynv_gpfifo_schedule_t, 2);


#define TINYNV_CTRL_CMD_DEBUG_READ_ALL_SM_ERROR_STATES 0x83de030cu
#define TINYNV_CTRL_CMD_DEBUG_READ_MMU_FAULT_INFO      0x83de0328u
#define TINYNV_DEBUG_MAX_SMS_PER_CALL 100
#define TINYNV_MMU_FAULT_ENTRIES 4

typedef struct {
  uint32_t hwwGlobalEsr, hwwWarpEsr, hwwWarpEsrPc, hwwGlobalEsrReportMask, hwwWarpEsrReportMask;
  uint64_t hwwEsrAddr, hwwWarpEsrPc64;
  uint32_t hwwCgaEsr, hwwCgaEsrReportMask;
} tinynv_sm_error_state_t;
TINYNV_SIZE(tinynv_sm_error_state_t, 48);
TINYNV_AT(tinynv_sm_error_state_t, hwwEsrAddr, 24);
TINYNV_AT(tinynv_sm_error_state_t, hwwWarpEsrPc64, 32);
TINYNV_AT(tinynv_sm_error_state_t, hwwCgaEsr, 40);


typedef struct {
  uint32_t hTargetChannel, numSMsToRead;
  tinynv_sm_error_state_t smErrorStateArray[TINYNV_DEBUG_MAX_SMS_PER_CALL];
  uint32_t mmuFaultInfo;
  struct { uint8_t valid, _pad[3]; uint32_t faultInfo; } mmuFault;
  uint32_t startingSM;
} tinynv_sm_error_states_t;
TINYNV_SIZE(tinynv_sm_error_states_t, 4824);
TINYNV_AT(tinynv_sm_error_states_t, smErrorStateArray, 8);
TINYNV_AT(tinynv_sm_error_states_t, mmuFaultInfo, 4808);
TINYNV_AT(tinynv_sm_error_states_t, mmuFault, 4812);
TINYNV_AT(tinynv_sm_error_states_t, startingSM, 4820);

typedef struct { uint64_t faultAddress; uint32_t faultType, accessType; } tinynv_mmu_fault_entry_t;
TINYNV_SIZE(tinynv_mmu_fault_entry_t, 16);
typedef struct {
  tinynv_mmu_fault_entry_t mmuFaultInfoList[TINYNV_MMU_FAULT_ENTRIES];
  uint32_t count;
} tinynv_mmu_fault_info_t;
TINYNV_SIZE(tinynv_mmu_fault_info_t, 72);
TINYNV_AT(tinynv_mmu_fault_info_t, count, 64);


#define TINYNV_PFAULT_TYPE_PDE                  0x0u
#define TINYNV_PFAULT_TYPE_PDE_SIZE             0x1u
#define TINYNV_PFAULT_TYPE_PTE                  0x2u
#define TINYNV_PFAULT_TYPE_VA_LIMIT_VIOLATION   0x3u
#define TINYNV_PFAULT_TYPE_UNBOUND_INST_BLOCK   0x4u
#define TINYNV_PFAULT_TYPE_PRIV_VIOLATION       0x5u
#define TINYNV_PFAULT_TYPE_RO_VIOLATION         0x6u
#define TINYNV_PFAULT_TYPE_WO_VIOLATION         0x7u
#define TINYNV_PFAULT_TYPE_PITCH_MASK_VIOLATION 0x8u
#define TINYNV_PFAULT_TYPE_WORK_CREATION        0x9u
#define TINYNV_PFAULT_TYPE_UNSUPPORTED_APERTURE 0xau
#define TINYNV_PFAULT_TYPE_CC_VIOLATION         0xbu
#define TINYNV_PFAULT_TYPE_UNSUPPORTED_KIND     0xcu
#define TINYNV_PFAULT_TYPE_REGION_VIOLATION     0xdu
#define TINYNV_PFAULT_TYPE_POISONED             0xeu
#define TINYNV_PFAULT_TYPE_ATOMIC_VIOLATION     0xfu


#define TINYNV_PFAULT_ACCESS_READ          0x0u
#define TINYNV_PFAULT_ACCESS_WRITE         0x1u
#define TINYNV_PFAULT_ACCESS_ATOMIC        0x2u
#define TINYNV_PFAULT_ACCESS_PREFETCH      0x3u
#define TINYNV_PFAULT_ACCESS_ATOMIC_WEAK   0x4u
#define TINYNV_PFAULT_ACCESS_PHYS_READ     0x8u
#define TINYNV_PFAULT_ACCESS_PHYS_WRITE    0x9u
#define TINYNV_PFAULT_ACCESS_PHYS_ATOMIC   0xau
#define TINYNV_PFAULT_ACCESS_PHYS_PREFETCH 0xbu


typedef struct { uint32_t bin_magic, bin_ver, bin_size, header_offset, data_offset, data_size; } tinynv_nvfw_bin_hdr_t;
TINYNV_SIZE(tinynv_nvfw_bin_hdr_t, 24);

typedef struct {
  uint32_t version, bootloaderOffset, bootloaderSize, bootloaderParamOffset, bootloaderParamSize;
  uint32_t riscvElfOffset, riscvElfSize, appVersion;
  uint32_t manifestOffset, manifestSize, monitorDataOffset, monitorDataSize, monitorCodeOffset, monitorCodeSize;
  uint32_t bIsMonitorEnabled, swbromCodeOffset, swbromCodeSize, swbromDataOffset, swbromDataSize;
  uint32_t fbReservedSize, bSignedAsCode;
} tinynv_riscv_ucode_desc_t;
TINYNV_SIZE(tinynv_riscv_ucode_desc_t, 84);
TINYNV_AT(tinynv_riscv_ucode_desc_t, manifestOffset, 32);
TINYNV_AT(tinynv_riscv_ucode_desc_t, monitorDataOffset, 40);
TINYNV_AT(tinynv_riscv_ucode_desc_t, monitorCodeOffset, 48);


#define TINYNV_GPFIFO_GPGET_OFF 0x88
#define TINYNV_GPFIFO_GPPUT_OFF 0x8c

#endif
