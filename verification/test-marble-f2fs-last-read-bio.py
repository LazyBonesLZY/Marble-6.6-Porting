#!/usr/bin/env python3
"""Check actual F2FS read functions with ordinary synthetic backing operations."""
import os
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) != 3:
    raise SystemExit("usage: test-marble-f2fs-last-read-bio.py original-data.c updated-data.c")

OLD, NEW = (Path(p).read_text() for p in sys.argv[1:])
NAMES = ('f2fs_read_single_page', 'f2fs_mpage_readpages')

def extract(text, name):
    pat = rf'^static int {name}\([^{{]*?\n\{{.*?^\}}'
    hit = re.search(pat, text, re.S | re.M)
    assert hit, name
    return hit.group()

# The native producer and consumer must be the exact existing path, not a mock policy.
for text in (OLD, NEW):
    assert text.count('f2fs_read_single_page(') == 2
    assert 'last_block = block_in_file + nr_pages;' in extract(text, NAMES[0])
    assert 'ret = f2fs_map_blocks(inode, map, F2FS_GET_BLOCK_DEFAULT);' in extract(text, NAMES[0])
    assert 'folio_zero_segment(folio, 0, folio_size(folio));' in extract(text, NAMES[0])
    assert extract(text, NAMES[1]).count('max_nr_pages,') == 3
for x in (
    "f2fs_submit_read_bio(F2FS_I_SB(inode), bio, DATA);",
    "f2fs_wait_on_block_writeback(inode, block_nr);",
    "f2fs_need_verity(inode, index)",
    "f2fs_crypt_mergeable_bio(bio, inode, index, NULL)",
):
    assert extract(OLD, NAMES[0]).count(x) == extract(NEW, NAMES[0]).count(x) > 0
assert NEW.count("f2fs_grab_read_bio(inode, block_nr, bio_pages,") == 1

shim = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PAGE_SIZE 4096UL
#define F2FS_BLKSIZE PAGE_SIZE
#define BIO_MAX_VECS 256U
#define DATA 1
#define F2FS_RD_DATA 1
#define FS_DATA_READ_IO 1
#define NO_CHECK_TYPE 0
#define DATA_GENERIC_ENHANCE_READ 1
#define F2FS_GET_BLOCK_DEFAULT 0
#define F2FS_MAP_MAPPED (1U << 0)
#define NULL_CLUSTER ULONG_MAX
#define EFSCORRUPTED 117
#define F2FS_BYTES_TO_BLK(x) ((x)/PAGE_SIZE)
#define F2FS_I_SB(i) ((i)->sbi)
#define F2FS_I(i) (i)
#define prefetchw(p) ((void)0)
#define ERR_PTR(n) (void *)(intptr_t)(n)
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) > (uintptr_t)-4096)
typedef unsigned long pgoff_t;
typedef unsigned long sector_t;

struct f2fs_sb_info { int id; };
struct inode {
	struct f2fs_sb_info *sbi;
	int i_mode;
	int i_log_cluster_size, i_cluster_size;
	unsigned nr, eof, pattern;
	bool compressed, use_verity;
};
struct folio {
	pgoff_t index;
	bool uptodate, zeroed, unlocked;
	size_t len;
	unsigned long flags;
	int page;
};
struct readahead_control {
	struct inode *inode;
	struct folio *pages;
	unsigned nr, pos;
	bool disable_compression_at_tail;
};
struct f2fs_map_blocks {
	sector_t m_pblk, m_lblk, m_len;
	unsigned m_flags, m_seg_type;
	pgoff_t *m_next_pgofs, *m_next_extent;
	bool m_may_create;
};
struct bio { unsigned vecs, used, num; sector_t last_b; bool submitted; };
struct compress_ctx {
	struct inode *inode;
	int log_cluster_size, cluster_size;
	pgoff_t cluster_idx;
	void *rpages,*cpages;
	unsigned nr_rpages,nr_cpages;
};
static struct bio bios[1024];
static struct folio folios[352];
static unsigned allocated, submitted, touched, small_eligible_allocs, initial_capacity;
static unsigned capacity_units, reserved_slab_units, eligible_tail, attempt_pos, total_folios;
static unsigned read_case;
static sector_t last_waited;
static uint64_t shape;
static void trace(uint32_t event, uint64_t v)
{
	shape=(shape ^ ((v<<8)|event))*UINT64_C(1099511628211);
}
static void check(bool result)
{
	if (!result)
		abort();
}
static unsigned readahead_count(struct readahead_control *r)
{
	return r->nr;
}
static struct folio *readahead_folio(struct readahead_control *r)
{
	check(r->pos < r->nr);
	attempt_pos=r->pos;
	if (r->disable_compression_at_tail && r->pos == r->nr-1)
		r->inode->compressed=false;
	return &r->pages[r->pos++];
}
static pgoff_t folio_index(struct folio *f) { return f->index; }
static bool folio_test_uptodate(struct folio *f) { return f->uptodate; }
static bool folio_test_swapcache(struct folio *f) { return false; }
static size_t folio_size(struct folio *f) { return f->len; }
static void folio_mark_uptodate(struct folio *f) { f->uptodate=true; }
static void folio_zero_segment(struct folio *f, unsigned int start, size_t end)
{
	check(start==0 && end==f->len);
	f->zeroed=true; trace(9,f->index);
}
static void folio_unlock(struct folio *f)
{
	check(!f->unlocked);
	f->unlocked=true; trace(10,f->index);
}
static unsigned long f2fs_readpage_limit(struct inode *i) { return PAGE_SIZE*i->eof; }
static bool f2fs_need_verity(struct inode *i, pgoff_t index) { return i->use_verity; }
static bool fsverity_verify_folio(struct folio *f) { trace(11,f->index); return true; }
static int cleancache_get_page(int *inodepg)
{
	return read_case == 4 && *inodepg % 2 == 0 ? 0 : -ENOENT;
}
static bool f2fs_is_valid_blkaddr(struct f2fs_sb_info *s, sector_t n, int type)
{
	check(type == DATA_GENERIC_ENHANCE_READ && n > 0);
	trace(12,n); return true;
}
static unsigned raw_block(const struct inode *i, unsigned page) {
	if (i->pattern == 2 && page % 3 == 1)
		return 0;
	if (i->pattern == 3)
		return 100+page+3*(page/6);
	if (i->pattern == 7 && page == i->nr-1)
		return 4000+page;
	return 100+page*(i->pattern==1?3:1);
}
static int f2fs_map_blocks(struct inode *i,struct f2fs_map_blocks *m,int type)
{
	check(type==F2FS_GET_BLOCK_DEFAULT && m->m_lblk<i->eof && m->m_len>0);
	trace(1,m->m_lblk);
	trace(2,m->m_len);
	m->m_pblk=raw_block(i,m->m_lblk);
	if (i->pattern==8 && m->m_lblk==i->nr-1)
		return -EAGAIN; /* ordinary transient read outcome */
	m->m_flags = m->m_pblk ? F2FS_MAP_MAPPED : 0;
	if (m->m_pblk) {
		pgoff_t n=1;
		while (n<m->m_len && m->m_lblk+n<i->nr &&
		       raw_block(i,m->m_lblk+n)==m->m_pblk+n)
			n++;
		m->m_len=n;
	}
	return 0;
}
static bool page_is_mergeable(struct f2fs_sb_info *s,struct bio *b,sector_t last,sector_t next)
{
	check(!b->submitted && b->used && last==b->last_b);
	trace(3,last);
	return next==last+1;
}
static bool f2fs_crypt_mergeable_bio(struct bio *b,struct inode *i,pgoff_t p,void *unused)
{
	trace(4,p); return i->pattern!=5 || p%5!=0;
}
static unsigned f2fs_ra_op_flags(struct readahead_control *r) { return r ? 1 : 0; }
static struct bio *f2fs_grab_read_bio(struct inode *i,sector_t b,unsigned int n,
				      unsigned int op,pgoff_t index,bool for_write)
{
	unsigned v=n>BIO_MAX_VECS ? BIO_MAX_VECS : n;
	check(!for_write && v>0);
	trace(5,b); trace(6,((uint64_t)op<<32)|index);
	if (i->pattern==9 && index==i->nr-1)
		return ERR_PTR(-ENOMEM);
	check(allocated<sizeof(bios)/sizeof(*bios));
	struct bio *p=&bios[allocated++];
	*p=(struct bio){.vecs=(v<=4 ? 4 : v),.num=allocated,.last_b=b-1};
	capacity_units+=v;
	reserved_slab_units+=v<=4?0:v<=16?16:v<=64?64:v<=128?128:256;
	/* Record the actual successful terminal allocation for ordinary real reading. */
	if (op && index==i->nr-1 && attempt_pos==total_folios-1 && eligible_tail) {
		small_eligible_allocs+=(n==1 && initial_capacity>1);
	}
	return p;
}
static void f2fs_wait_on_block_writeback(struct inode *i,sector_t b)
{
	last_waited=b; trace(7,b);
}
static bool bio_add_folio(struct bio *b,struct folio *f,unsigned len,unsigned offs)
{
	check(!b->submitted && len==PAGE_SIZE && offs==0);
	if (b->used==b->vecs)
		return false;
	b->used++; b->last_b=last_waited; trace(8,f->index); touched++;
	return true;
}
static void inc_page_count(struct f2fs_sb_info *s,int t) { check(t==F2FS_RD_DATA); }
static void f2fs_update_iostat(struct f2fs_sb_info *s,void *p,int t,unsigned sz)
{
	check(t==FS_DATA_READ_IO && sz==F2FS_BLKSIZE);
}
static void f2fs_submit_read_bio(struct f2fs_sb_info *s,struct bio *b,int type)
{
	check(!b->submitted && b->used && type==DATA);
	trace(13,((uint64_t)b->num<<32)|b->used);
	b->submitted=true;
	submitted++;
}
/* Preserve the shape of the existing compressed route, with no disk fixture. */
#ifdef CONFIG_F2FS_FS_COMPRESSION
static bool f2fs_compressed_file(struct inode *i) { return i->compressed; }
static bool f2fs_cluster_is_empty(struct compress_ctx *cc) { return cc->nr_rpages==0; }
static bool f2fs_cluster_can_merge_page(struct compress_ctx *cc,pgoff_t index)
{
	return !cc->nr_rpages || cc->cluster_idx==index/(unsigned)cc->cluster_size;
}
static int f2fs_is_compressed_cluster(struct inode *i,pgoff_t idx)
{
	trace(14,idx);
	return i->pattern==6 || i->pattern==10;
}
static int f2fs_init_compress_ctx(struct compress_ctx *cc) { return 0; }
static void f2fs_compress_ctx_add_page(struct compress_ctx *cc,struct folio *f)
{
	cc->cluster_idx=f->index/(unsigned)cc->cluster_size;
	cc->nr_rpages++; trace(15,f->index);
}
static void f2fs_destroy_compress_ctx(struct compress_ctx *cc,bool value)
{
	check(!value);
	cc->cluster_idx=NULL_CLUSTER; cc->nr_rpages=0;
}
static int f2fs_read_multi_pages(struct compress_ctx *cc,struct bio **b,
				 unsigned pages,sector_t *last,struct readahead_control *r,bool write)
{
	check(!write && cc->nr_rpages && pages==initial_capacity);
	trace(16,((uint64_t)pages<<32)|cc->nr_rpages);
	return 0;
}
#else
static bool f2fs_compressed_file(struct inode *i) { return false; }
#endif
'''

harness = r'''
int main(void)
{
	const unsigned sizes[]={1,2,3,4,5,7,15,16,17,32,63,64,65,98,127,128,129,255,256,257,328};
	struct f2fs_sb_info fs;
	for (unsigned a=0;a<sizeof(sizes)/sizeof(*sizes);++a)
	for (unsigned pat=0;pat<11;++pat)
	for (unsigned type=0;type<5;++type)
	for (unsigned verity=0;verity<2;++verity)
	for (unsigned edge=0;edge<3;++edge) {
		unsigned num=sizes[a];
		struct inode in={.sbi=&fs,.i_mode=type==2?S_IFDIR:S_IFREG,.i_log_cluster_size=2,
				 .i_cluster_size=4,.nr=num,.eof=num-edge*(num>3),.pattern=pat,
				 .compressed=(type==1 || type==4),.use_verity=verity};
		struct readahead_control rac={.inode=&in,.pages=folios,.nr=num,
					 .disable_compression_at_tail=(type==4)};
		shape=UINT64_C(1469598103934665603);
		submitted=allocated=touched=small_eligible_allocs=capacity_units=reserved_slab_units=attempt_pos=0;
		read_case=pat; total_folios=initial_capacity=num;
		eligible_tail=(type==0 || (type==4 && pat!=6 && pat!=10));
#ifndef CONFIG_F2FS_FS_COMPRESSION
		eligible_tail=(type==0 || type==1 || type==4);
#endif
		for (unsigned j=0;j<num;++j)
			folios[j]=(struct folio){.index=j,.len=type==3?PAGE_SIZE*2:PAGE_SIZE,.page=j};
		int ret=f2fs_mpage_readpages(&in,&rac,NULL);
		check(rac.pos==num && allocated==submitted);
		for (unsigned j=0;j<num;++j)
			trace(17,(j<<3)|(folios[j].uptodate<<2)|(folios[j].zeroed<<1)|folios[j].unlocked);
		printf("%llu %d %u %u %u %u %u %u %u\n",(unsigned long long)shape,ret,
		       allocated,submitted,touched,capacity_units,reserved_slab_units,
		       small_eligible_allocs,eligible_tail);
	}
	for (unsigned pat=0;pat<11;++pat) {
		struct inode in={.sbi=&fs,.i_mode=S_IFREG,.i_log_cluster_size=2,.i_cluster_size=4,
				 .nr=1,.eof=1,.pattern=pat,.compressed=false,.use_verity=true};
		shape=0; submitted=allocated=touched=small_eligible_allocs=capacity_units=reserved_slab_units=attempt_pos=0;
		read_case=pat; total_folios=initial_capacity=1; eligible_tail=0;
		struct folio f={.index=0,.len=PAGE_SIZE,.page=0};
		int ret=f2fs_mpage_readpages(&in,NULL,&f);
		printf("%llu %d %u %u %u %u %u %u %u\n",(unsigned long long)shape,ret,
		       allocated,submitted,touched,capacity_units,reserved_slab_units,
		       small_eligible_allocs,eligible_tail);
	}
}
'''
cases=changed=slab=0
with tempfile.TemporaryDirectory(prefix='f2fs-tail-vector-') as td:
    td=Path(td)
    for compressed in (False, True):
        results=[]
        for i,text in enumerate((OLD,NEW)):
            work=td/f'branch-{compressed}-{i}.c'; obj=work.with_suffix('')
            work.write_text(('#define CONFIG_F2FS_FS_COMPRESSION 1\n' if compressed else '')+
                            shim+"\n"+"\n".join(extract(text,n) for n in NAMES)+"\n"+harness)
            cmd=shlex.split(os.environ.get('CC','cc'))+[
                "-std=gnu11","-O2","-fsanitize=undefined","-fno-sanitize-recover=all",
                "-Werror=implicit-function-declaration",str(work),"-o",str(obj)]
            subprocess.run(cmd,check=True)
            out=subprocess.check_output([str(obj)],text=True)
            results.append([tuple(map(int, l.split())) for l in out.splitlines()])
        assert len(results[0])==len(results[1])
        for old,new in zip(*results):
            assert old[:5]==new[:5], (compressed, old, new)
            assert old[-1]==new[-1] and new[5]<=old[5] and new[6]<=old[6]
            if old[5]!=new[5]:
                assert new[-1] and not old[-2] and new[-2]==1, (old,new)
                changed+=1
            if old[6]!=new[6]:
                assert old[5]!=new[5] and new[-2]==1
                slab+=1
            cases+=1
assert cases==13882 and 0<slab<=changed
print(f"{cases} exact-function host comparisons; {changed} smaller tail capacity requests; {slab} eliminate the external vector slab")
