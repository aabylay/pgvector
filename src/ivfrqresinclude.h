#ifndef IVFRQRESINCLUDE_H
#define IVFRQRESINCLUDE_H

/* GUCs (defined in ivfrqresinclude.c, registered in IvfrqresInit) */
extern bool ivfrqres_include_filter;
extern int	ivfrqres_include_mem;

/* Hook installation and custom scan registration (called from _PG_init) */
void		IvfrqresIncludeInit(void);

#endif
