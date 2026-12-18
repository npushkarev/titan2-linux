/* R89 has no CONFIG_PAGE_POOL, so page_pool_create is not exported. veth only needs a pool for XDP or for GRO
 * through NAPI. R89 cannot load XDP (no bpf syscall) and veth starts with GRO off, so the pool is never wanted;
 * asking for GRO with ethtool now returns EOPNOTSUPP instead of an unresolved symbol. */
#ifndef T2_VETH_COMPAT_H
#define T2_VETH_COMPAT_H
#include <linux/err.h>
#include <net/page_pool/types.h>
static inline struct page_pool *t2_no_page_pool(const struct page_pool_params *params)
{
	return ERR_PTR(-EOPNOTSUPP);
}
#define page_pool_create(params) t2_no_page_pool(params)
#endif
