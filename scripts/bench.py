# blocking time of one encoder call on HAProxy-sized pieces, and whole-body speed
import time, brotli, zstandard, sys
sys.path.insert(0,'/work/tests')
from lab import text
body=text(2_000_000)
P=15000
for name,lv in [("zstd",l) for l in (1,3,9,15,19,22)]+[("br",l) for l in (4,6,9,11)]:
    if name=="zstd":
        par=zstandard.ZstdCompressionParameters.from_level(lv,window_log=min(23,zstandard.ZstdCompressionParameters.from_level(lv).window_log))
        o=zstandard.ZstdCompressor(compression_params=par).compressobj(); step,end=o.compress,o.flush
    else:
        o=brotli.Compressor(quality=lv,lgwin=19); step,end=o.process,o.finish
    n=0;worst=0;t0=time.perf_counter()
    for i in range(0,len(body),P):
        t=time.perf_counter(); n+=len(step(body[i:i+P])); worst=max(worst,time.perf_counter()-t)
    t=time.perf_counter(); n+=len(end()); worst=max(worst,time.perf_counter()-t)
    print(f"{name} {lv}: ratio {len(body)/n:.2f} {len(body)/1e6/(time.perf_counter()-t0):.0f} MB/s worst call {worst*1000:.1f} ms",flush=True)
