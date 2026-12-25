#ifndef IVFINCRES2PREFILTER_H
#define IVFINCRES2PREFILTER_H

#include "postgres.h"

#include "storage/itemptr.h"

/*
 * Stub: ivfincres2 does not implement the B-tree TID prefilter.
 */
typedef struct Ivfincres2Prefilter Ivfincres2Prefilter;

static inline bool
Ivfincres2PrefilterContains(const Ivfincres2Prefilter *pf, ItemPointer tid)
{
	(void) pf;
	(void) tid;
	return true;
}

extern bool ivfincres2_prefilter;
extern int	ivfincres2_prefilter_mem;

#endif
