#ifndef IVFINCRABITQINCLUDE_H
#define IVFINCRABITQINCLUDE_H

/* GUCs (defined in ivfincrabitqinclude.c, registered in IvfincrabitqInit) */
extern bool ivfincrabitq_include_filter;
extern int	ivfincrabitq_include_mem;

/* Hook installation and custom scan registration (called from _PG_init) */
void		IvfincrabitqIncludeInit(void);

#endif
