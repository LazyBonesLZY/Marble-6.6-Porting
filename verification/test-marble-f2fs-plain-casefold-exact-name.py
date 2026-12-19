#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run actual F2FS lookup admission and Linux normalization on ordinary filename vectors.
Encrypted/no-key branches are narrow opaque delegates, not implementations of fscrypt."""
from pathlib import Path
import sys, subprocess as sp, re, itertools, os, json
from tempfile import TemporaryDirectory

N, patched = map(Path, sys.argv[1:3])
scratch = TemporaryDirectory(prefix="marble-f2fs-casefold-")
D = Path(scratch.name)
def write(x,s):(D/x).write_text(s)
def strip(s):return re.sub(r'^#include[^\n]*\n','',s,flags=re.M)
def cut(s,f):
 pos=re.search(r'(?m)^(?:static(?: inline)? )?(?:int|void|ssize_t|struct unicode_map \*|const struct utf8data \*)\s*'+re.escape(f)+r'\(',s).start()
 i=s.index('{',pos);lvl=1
 for j in range(i+1,len(s)):
  if s[j]=='{':lvl+=1
  if s[j]=='}':lvl-=1
  if not lvl:return s[pos:j+1]+'\n'
u=N/'fs/unicode'; core=(u/'utf8-core.c').read_text()
pre='''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <assert.h>
#include <string.h>
#include <stdbool.h>
#include <sys/types.h>
#include <limits.h>
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define EXPORT_SYMBOL_GPL(x)
#define EXPORT_SYMBOL(x)
#define MODULE_LICENSE(x)
typedef unsigned char u8;
typedef uint32_t u32;
struct qstr { const unsigned char *name; unsigned int len; };
'''
uni=strip((N/'include/linux/unicode.h').read_text())+strip((u/'utf8n.h').read_text())+strip((u/'utf8data.c_shipped').read_text())+strip((u/'utf8-norm.c').read_text())+cut(core,'utf8_casefold')+cut(core,'utf8_strncasecmp_folded')+cut(core,'find_table_version')
write('native-unicode.inc',uni)
pre+='#include "native-unicode.inc"\n'
pre+='''
#define IS_ENABLED(x) (x)
#define CONFIG_UNICODE 1
#define CONFIG_FS_ENCRYPTION 1
#define F2FS_NAME_LEN 255
#define F2FS_SB(x) (x)
#define GFP_NOFS 0
#define f2fs_cf_name_slab 0
#define IS_ENCRYPTED(d) ((d)->encrypted)
#define IS_CASEFOLDED(d) ((d)->casefold)
#define sb_has_strict_encoding(s) ((s)->strict)
#define f2fs_kmem_cache_alloc(c,g,f,k) malloc(F2FS_NAME_LEN)
#define kmem_cache_free(s,b) free(b)
struct super_block {const struct unicode_map *s_encoding; int strict;};
struct inode {struct super_block *i_sb; int encrypted; int casefold;};
struct fscrypt_str {unsigned char *name; u32 len;};
struct fscrypt_name {const struct qstr *usr_fname;struct fscrypt_str disk_name,crypto_buf;};
struct f2fs_filename {const struct qstr *usr_fname;struct fscrypt_str cf_name,disk_name,crypto_buf;};
#define FSTR_TO_QSTR(f) ((struct qstr){(f)->name,(f)->len})
#define QSTR_INIT(o,n) ((struct qstr){(o),(n)})
static bool is_dot_dotdot(const u8 *p,u32 n) {return (n==1&&p[0]=='.')||(n==2&&p[0]=='.'&&p[1]=='.');}
static unsigned folded_calls, cipher_delegate, noncf_delegate;
static int fscrypt_match_name(const struct fscrypt_name *f,const u8 *de,u32 n) {
 ++noncf_delegate;
 return n==f->disk_name.len && !memcmp(f->disk_name.name,de,n);
}
'''
before=(N/'fs/f2fs/dir.c').read_text();after=patched.read_text()
pre+=cut(before,'f2fs_init_casefolded_name')
# Keep the pre-existing encrypted branch opaque; its body and entry are byte-identical.
func=cut(before,'f2fs_match_ci_name'); assert func==cut(after,'f2fs_match_ci_name')
a=func.index('if (IS_ENCRYPTED'); b=func.index('res = utf8_strncasecmp_folded')
prev=func[:a];prev=re.sub(r'\s*struct fscrypt_str decrypted_name[^;]*;','',prev)
func=prev+'if (IS_ENCRYPTED(dir)) { ++cipher_delegate; return 41; }\n\t++folded_calls;\n\t'+func[b:]
func=func.replace('out:\n\tkfree(decrypted_name.name);','')
pre+=func
for state,s in [('before',before),('after',after)]:
 pre+=cut(s,'f2fs_match_name').replace('f2fs_match_name(',state+'_match_name(',1)
# Call each implementation using the same successfully prepared lookup.
vectors=[".","..","Song.MP3","song.mp3","SONG.MP3","Camera","camera","Case_fold","E\u0301","É","é","e\u0301","Straße","STRASSE","straße","ß","SS","σ","Σ","ς","Ω","ω","ＡＢ","AB","東京","人","한","한","🦆","🪷","\u200b","x\u200by","xy","\u0301","\u0301\u0327","a\u0327\u0301","a\u0301\u0327","\u00ad","\ufb03","ffi"]
data=[v.encode() for v in vectors]+[b"A",b"a",b"a"*253,b"a"*254,b"a"*255,b"X"*254,b"x"*254,b"a"*252+"ß".encode(),"ß".encode()*126,b"\x80",b"\xc3",b"\xf0\x9f",b"ab\xff",b"\xc0\xaf",b"x\xef\xbf",b"x\xe2("+b"z"]
for i in range(32):data.extend([('File-%02d.txt'%i).encode(),('file-%02d.TXT'%i).encode()])
data=list(dict.fromkeys(data))
pre+='static const struct qstr strs[]={\n'+''.join(' { (const u8*)"'+''.join('\\x%02x'%b for b in v)+'",%d },\n'%len(v) for v in data)+'};\n'
tail='''
int main(void){
 unsigned long n=0, fast=0, same=0, num_enc=0, num_opaque=0, num_rej=0, num_fallback=0;
 unsigned long us_before=0, us_after=0;
 const unsigned int vers[]={UNICODE_AGE(12,1,0),UNICODE_AGE(9,0,0)};
 for(unsigned x=0;x<ARRAY_SIZE(vers);x++) {
  struct unicode_map um={.version=vers[x],.tables=&utf8_data_table};
  um.ntab[UTF8_NFDI]=find_table_version(um.tables->utf8nfdidata,um.tables->utf8nfdidata_size,um.version);
  um.ntab[UTF8_NFDICF]=find_table_version(um.tables->utf8nfdicfdata,um.tables->utf8nfdicfdata_size,um.version);
  assert(um.ntab[0]&&um.ntab[1]);
  for(int strict=0;strict<=1;strict++) for(int mode=0;mode<5;mode++) {
   struct super_block sb={.s_encoding=&um,.strict=strict};
   /* 0 normal casefold; 1 non-casefold; 2 ordinary encrypted delegate
      3 encrypted lookup without a prepared fold; 4 unencrypted recovery fallback */
   struct inode dir={&sb,mode==2||mode==3,mode!=1};
   for(size_t i=0;i<ARRAY_SIZE(strs);i++){
    struct f2fs_filename f={.usr_fname=&strs[i],
       .disk_name={.name=(u8*)strs[i].name,.len=strs[i].len}};
    int rc=0;
    if(mode!=3)rc=f2fs_init_casefolded_name(&dir,&f);
    if(mode==4 && f.cf_name.name){free(f.cf_name.name); f.cf_name.name=NULL;}
    if(rc){assert(strict && !f.cf_name.name); num_rej++;continue;}
    for(size_t j=0;j<ARRAY_SIZE(strs);j++) {
     unsigned t0,t1,c0,c1,r0,r1;
     const u8* e=strs[j].name; u32 en=strs[j].len;
     folded_calls=cipher_delegate=noncf_delegate=0;
     int old=before_match_name(&dir,&f,e,en); t0=folded_calls;c0=cipher_delegate;r0=noncf_delegate;
     folded_calls=cipher_delegate=noncf_delegate=0;
     int now=after_match_name(&dir,&f,e,en); t1=folded_calls;c1=cipher_delegate;r1=noncf_delegate;
     bool eligible=f.cf_name.name && !IS_ENCRYPTED(&dir) && en==strs[i].len && !memcmp(e,strs[i].name,en);
     assert(old==now);assert(c0==c1 && r0==r1);assert(t0==t1+eligible);
     if(eligible){assert(old==1);fast++;} else same++;
     num_enc+=c0;num_opaque+=r0;num_fallback+=t1;
     us_before+=t0;us_after+=t1;++n;
    }
    free(f.cf_name.name);
   }
  }
 }
 assert(n>100000 && fast && same && num_enc && num_opaque && num_rej && num_fallback);
 printf("{\\"cases\\":%lu,\\"exact_shortcuts\\":%lu,\\"unchanged_paths\\":%lu,\\"unicode_before\\":%lu,\\"unicode_after\\":%lu,\\"unchanged_cipher_delegations\\":%lu,\\"unchanged_opaque_delegations\\":%lu,\\"setup_rejections\\":%lu}\\n",n,fast,same,us_before,us_after,num_enc,num_opaque,num_rej);
 return 0;
}
'''
write('host.c',pre+tail)
cc=os.environ.get('HOSTCC','gcc')
sp.run([cc,'-std=gnu11','-fsanitize=address,undefined','-fno-sanitize-recover=all','-funsigned-char','-fno-omit-frame-pointer','-Wno-pointer-sign','-O1',str(D/'host.c'),'-o',str(D/'check')],check=True)
q=sp.run([str(D/'check')],check=True,capture_output=True,text=True)
print(q.stdout.strip()); json.loads(q.stdout)
scratch.cleanup()
