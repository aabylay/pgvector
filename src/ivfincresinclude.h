#ifndef IVFINCRESINCLUDE_H
#define IVFINCRESINCLUDE_H

/*
 * Included-column chains for ivfincres. See docs/filtered-ivf.md.
 * The prefilter custom scan is a separate node and is not modified here.
 */

/* GUCs (defined in ivfincresinclude.c, registered in IvfincresInit) */
extern bool ivfincres_include_filter;
extern int	ivfincres_include_mem;

/* Hook installation and custom scan registration (called from _PG_init) */
void		IvfincresIncludeInit(void);

#endif
