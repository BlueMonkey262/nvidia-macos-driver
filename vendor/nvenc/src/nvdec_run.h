// nvdec_run.h: one picture on Pascal's decoder, sent again when the engine fails it.
// While other programs decode or copy, about one 4K HEVC picture in a hundred comes back from a Tesla P100 with an error
// (status 0x9, no blocks decoded) and now and then one stops the engine for everybody until it is reset. The same commands
// decode it correctly the next time. Unnoticed, a failed picture is shown wrong, and so is every later one predicted from it.
#pragma once
#include "channel.h"
#include "gpucopy.h"

// The picture's methods, EXECUTE last, are written and not yet submitted. status: the engine's nvdec_status_s.
// Returns true when the engine completed it; *again counts the times it was sent again.
bool nvdec_run(Chan *c, const RmMem *sem, NvU32 *semval, const RmMem *status, unsigned *again);
