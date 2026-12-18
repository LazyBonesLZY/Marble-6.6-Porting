# SPDX-License-Identifier: GPL-2.0-only
import difflib, hashlib, pathlib, sys
w=pathlib.Path(__file__).parent
s=pathlib.Path(sys.argv[1]).read_bytes()
gitid=hashlib.sha1(b"blob "+str(len(s)).encode()+b"\0"+s).hexdigest()
if gitid != "edabe21ef3038828cfdf2a1a6137e60c2d5fc2ef":
    sys.exit("unexpected native Marble 6.6 sch_fq.c; review new base")
text=s.decode()
def repl(a,b):
    global text
    if text.count(a) != 1: raise ValueError(a)
    text=text.replace(a,b,1)
repl("static void fq_gc(struct fq_sched_data *q,",
     "static bool fq_gc(struct fq_sched_data *q,")
repl("\tif (!fcnt)\n\t\treturn;\n\n\tfor (i = fcnt;",
     "\tif (!fcnt)\n\t\treturn false;\n\n\tfor (i = fcnt;")
repl("\tkmem_cache_free_bulk(fq_flow_cachep, fcnt, tofree);\n}",
     "\tkmem_cache_free_bulk(fq_flow_cachep, fcnt, tofree);\n\treturn true;\n}")
repl("\tstruct rb_root *root;\n\tstruct fq_flow *f;\n\n\t/* warning:",
     "\tstruct rb_root *root;\n\tstruct fq_flow *f;\n\tbool gc_done;\n\n\t/* warning:")
repl("\tif (q->flows >= (2U << q->fq_trees_log) &&\n\t    q->inactive_flows > q->flows/2)\n\t\tfq_gc(q, root, sk);\n\n\tp = &root->rb_node;",
     "\tgc_done = q->flows >= (2U << q->fq_trees_log) &&\n\t\t  q->inactive_flows > q->flows / 2;\n\tif (gc_done)\n\t\tfq_gc(q, root, sk);\n\nlookup:\n\tp = &root->rb_node;")
repl("\n\tf = kmem_cache_zalloc(fq_flow_cachep, GFP_ATOMIC | __GFP_NOWARN);",
     "\n\t/* Below the normal GC threshold, reclaim old detached flows only\n"
     "\t * on a miss. An erase invalidates the insertion slot, so find it\n"
     "\t * again before linking the new flow. Keep ordinary hits single-pass.\n"
     "\t */\n"
     "\tif (!gc_done && q->inactive_flows && fq_gc(q, root, sk)) {\n"
     "\t\tgc_done = true;\n"
     "\t\tgoto lookup;\n"
     "\t}\n"
     "\n\tf = kmem_cache_zalloc(fq_flow_cachep, GFP_ATOMIC | __GFP_NOWARN);")
(w/"sch_fq.old.c").write_bytes(s)
(w/"sch_fq.new.c").write_text(text)
name="net/sched/sch_fq.c"
patch="diff --git a/"+name+" b/"+name+"\n"+"".join(difflib.unified_diff(s.decode().splitlines(True),text.splitlines(True),"a/"+name,"b/"+name,n=3))
(w/"marble-sch-fq-cold-bucket-gc.patch").write_text(patch)
# Pull the actual functions from each C file. The test doesn't reimplement the policy.
keys=("fq_flow_set_detached", "fq_flow_is_detached", "fq_flow_is_throttled", "fq_gc_candidate", "fq_gc", "fq_classify")
def extract(c,name):
    import re
    pos=re.search(r"^static[^\n]*\b"+name+r"\(",c,re.M).start()
    start=c.index("{", pos); dep=0
    for k in range(start,len(c)):
        dep+=(c[k]=="{")-(c[k]=="}")
        if not dep: return c[pos:k+1]
    raise AssertionError(name)
for n, c in (("old",s.decode()),("new",text)):
    (w/("actual_"+n+".h")).write_text("\n\n".join(extract(c,key) for key in keys)+"\n")
