#ifndef __MTK_SSPM_SYNC_WRITE_H
#define __MTK_SSPM_SYNC_WRITE_H
#include <linux/io.h>
#define mt_reg_sync_writel(v, a) writel((v), (a))
#define mt_reg_sync_writew(v, a) writew((v), (a))
#define mt_reg_sync_writeb(v, a) writeb((v), (a))
#endif
