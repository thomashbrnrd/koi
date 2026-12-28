// irs: the Joy-Con IR camera (Nintendo Labo). No camera: every processor is accepted and its state in the
// shared memory stays zeroed (no frames), which the game reads as "no image yet".
#include "../ipc64.h"

static KSharedMem *irs_shmem;
static uint32_t irs_shmem_handle;

SERVICE("irs", irs) {
    (void)s;
    switch (req->cmd) {
    case 304:  // GetIrsensorSharedMemoryHandle
        if (!irs_shmem) irs_shmem = kernel_create_shared_memory(0x8000, NULL, &irs_shmem_handle);
        resp->copy_handles[resp->ncopy++] = irs_shmem_handle;
        break;
    case 309: {  // GetImageTransferProcessorState -> state {u64 sampling_number, u32 ambient_noise, u32 pad} + image
        IpcBuf *b = out_buf(req, 0);
        if (b) memset(G2H(b->addr), 0, b->size);
        memset(resp->data, 0, 0x10);
        resp_size(resp, 0x10);
        break;
    }
    case 311: {  // GetNpadIrCameraHandle(npad id) -> IrCameraHandle {u8 npad index, u8 npad type, u8[2]}
        uint32_t id = IN(uint32_t, 0);
        uint8_t index = id < 8 ? (uint8_t)id : id == 0x20 ? 8 : 9;  // No1..No8, Handheld, Other
        OUT(uint32_t, 0) = index;
        resp_size(resp, 4);
        break;
    }
    // 302/303 Activate/DeactivateIrsensor, 305 StopImageProcessor, 306-308/310/312/316/317 Run*Processor,
    // 313 SuspendImageProcessor, 314 CheckFirmwareVersion, 315 SetFunctionLevel, 318 StopImageProcessorAsync,
    // 319 ActivateIrsensorWithFunctionLevel: accept
    default:
        if (req->cmd < 302 || req->cmd > 319) ipc_report_unhandled(s, req);
    }
}
