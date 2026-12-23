/* nvvtemp: sends the temperature of a card on the closed 580 core (kexts/NVRMVolta) every 2 s to gpu_fan_host.py ("GPUT 35", UDP 47850).
 * It asks the resource manager for the reading of the GPU's own sensor. Run it as a launchd job with KeepAlive: it ends when the card is not there.
 * build: against NVK's nvRmApi.c and nvrm_xnu.c and the 580 headers, as tools/nvmtl-smi/build.sh does     run: nvvtemp ADDRESS */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvRmApi.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl2080/ctrl2080thermal.h"
#include "class/cl0080.h"
#include "class/cl2080.h"

static struct NvRmApi rm;
static NvHandle client, device, sub;

static int openCard(void)
{
    rm.fd = NVRM_OPEN(NVRM_CTL_NODE_NAME);
    if (rm.fd < 0 || nvRmApiAlloc(&rm, 0, &client, NV01_ROOT_CLIENT, NULL) != NV_OK) return -1;
    rm.hClient = client;
    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids; memset(&ids, 0xff, sizeof ids);
    if (nvRmApiControl(&rm, client, NV0000_CTRL_CMD_GPU_GET_ATTACHED_IDS, &ids, sizeof ids) != NV_OK || ids.gpuIds[0] == NV0000_CTRL_GPU_INVALID_ID) return -2;
    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS info = { .gpuId = ids.gpuIds[0] };
    if (nvRmApiControl(&rm, client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &info, sizeof info) != NV_OK) return -3;
    NV0080_ALLOC_PARAMETERS d = { .deviceId = info.deviceInstance, .hClientShare = client };
    NV2080_ALLOC_PARAMETERS s = { .subDeviceId = info.subDeviceInstance };
    return nvRmApiAlloc(&rm, client, &device, NV01_DEVICE_0, &d) != NV_OK || nvRmApiAlloc(&rm, device, &sub, NV20_SUBDEVICE_0, &s) != NV_OK ? -4 : 0;
}

static NvU32 temperature(int *c)    /* the first sensor: the GPU itself, whole degrees */
{
    static NV2080_CTRL_THERMAL_SYSTEM_EXECUTE_V2_PARAMS q; memset(&q, 0, sizeof q);
    q.clientAPIVersion = THERMAL_SYSTEM_API_VER; q.clientAPIRevision = THERMAL_SYSTEM_API_REV;
    q.clientInstructionSizeOf = sizeof q.instructionList[0]; q.instructionListSize = 1;
    q.instructionList[0].opcode = NV2080_CTRL_THERMAL_SYSTEM_GET_STATUS_SENSOR_READING_OPCODE;
    NvU32 st = nvRmApiControl(&rm, sub, NV2080_CTRL_CMD_THERMAL_SYSTEM_EXECUTE_V2, &q, sizeof q);
    *c = q.instructionList[0].operands.getStatusSensorReading.value;
    return st ? st : q.instructionList[0].result;
}

int main(int argc, char **argv)
{
    struct sockaddr_in to = { .sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(47850) };
    if (argc != 2 || inet_pton(AF_INET, argv[1], &to.sin_addr) != 1) { fprintf(stderr, "usage: nvvtemp ADDRESS\n"); return 2; }
    const int e = openCard(); if (e) { fprintf(stderr, "nvvtemp: no running card (%d)\n", e); return 1; }
    for (int s = socket(AF_INET, SOCK_DGRAM, 0);; sleep(2)) {
        int t; char b[32]; if (temperature(&t)) return 3;       /* a value that cannot be read is never made up: the host notices the silence */
        sendto(s, b, (size_t)snprintf(b, sizeof b, "GPUT %d", t), 0, (struct sockaddr *)&to, sizeof to);
    }
}
