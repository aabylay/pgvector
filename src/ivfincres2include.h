#ifndef IVFINCRES2INCLUDE_H
#define IVFINCRES2INCLUDE_H

/*
 * Included-column chains for ivfincres2, ordered by residual distance.
 */

/* GUCs (defined in ivfincres2include.c, registered in Ivfincres2Init) */
extern bool ivfincres2_include_filter;
extern int	ivfincres2_include_mem;

/* Hook installation and custom scan registration (called from _PG_init) */
void		Ivfincres2IncludeInit(void);

#endif
