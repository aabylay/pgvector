#ifndef IVFINCRESPREFILTER_H
#define IVFINCRESPREFILTER_H

#include "postgres.h"

#include "storage/itemptr.h"

/*
 * Stub: the residual include copy does not implement the B-tree TID
 * prefilter. Scan code still has the original hooks, which stay inactive.
 */
typedef struct IvfincresPrefilter IvfincresPrefilter;

static inline bool
IvfincresPrefilterContains(const IvfincresPrefilter * pf, ItemPointer tid)
{
	(void) pf;
	(void) tid;
	return true;
}

extern bool ivfincres_prefilter;
extern int	ivfincres_prefilter_mem;

#endif
