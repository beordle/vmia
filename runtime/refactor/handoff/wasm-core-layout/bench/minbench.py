import os,sys,subprocess,time,statistics,collections
S=os.environ['WB']  # a directory: base/ (the old tree), out-V/vmia.wasm, aot-V/img.idx, root.pack
REPO=os.environ.get('REPO', '.')
rounds=int(sys.argv[1]); mode=sys.argv[2]; vs=sys.argv[3:]
def emb(v): return f'{S}/base/runtime/embed/js/node.mjs' if v=='base' else f'{REPO}/runtime/embed/js/node.mjs'
W=[('shloop20k',['/bin/busybox','sh','-c','i=0; while [ $i -lt 20000 ]; do i=$((i+1)); done']),
   ('shloop100k',['/bin/busybox','sh','-c','i=0; while [ $i -lt 100000 ]; do i=$((i+1)); done']),
   ('sort',['/bin/busybox','sh','-c','seq 1 20000 | sort -r | tail -1']),
   ('md5',['/bin/busybox','sh','-c','for i in 1 2 3 4 5 6 7 8; do md5sum /bin/busybox /mix; done']),
   ('mix',['/mix','3000000'])]
d=collections.defaultdict(list)
for r in range(rounds):
  for w,a in W:
    for v in (vs if r%2==0 else vs[::-1]):
      cmd=['taskset','-c','2','node','--single-threaded',emb(v),'--wasm',f'{S}/out-{v}/vmia.wasm']
      if mode=='aot': cmd+=['--aot',f'{S}/aot-{v}/img.idx']
      cmd+=['--image',f'b={S}/root.pack','run','b']+a
      t0=time.monotonic(); subprocess.run(cmd,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True); d[(v,w)].append(time.monotonic()-t0)
for w,_ in W:
  b=d[(vs[0],w)]
  print(w,*[f'{v}: min {min(d[(v,w)])*1000:.0f} ({min(d[(v,w)])/min(b):.3f}) med {statistics.median(d[(v,w)])*1000:.0f} ({statistics.median(d[(v,w)])/statistics.median(b):.3f})' for v in vs],flush=True)
