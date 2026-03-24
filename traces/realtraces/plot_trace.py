import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np

times = []
lbas = []
sizes = []
types = []

with open('traces/realtraces/trace_opt_7b_mqsim_512tok_cache_drop.trace') as f:
    for line in f:
        parts = line.strip().split()
        if len(parts) < 5:
            continue
        times.append(int(parts[0]))
        lbas.append(int(parts[2]))
        sizes.append(int(parts[3]))
        types.append(int(parts[4]))

times = np.array(times)
lbas = np.array(lbas)
sizes = np.array(sizes)
types = np.array(types)

# Convert time to milliseconds (trace is in nanoseconds)
times_ms = times / 1e6

reads = types == 1
writes = types == 0

fig, ax = plt.subplots(figsize=(14, 7))

from matplotlib.lines import Line2D

# Map size_sectors to marker area: log-scale so 8 sect -> 1 pt^2, 1024 sect -> 50 pt^2
def size_to_marker(s):
    log_s = np.log2(np.clip(s, 1, None))
    log_min, log_max = np.log2(8), np.log2(1024)
    return 1 + (log_s - log_min) / (log_max - log_min) * 49

read_ms = size_to_marker(sizes[reads])
write_ms = size_to_marker(sizes[writes])

ax.scatter(times_ms[reads], lbas[reads], s=read_ms, alpha=0.4, c='blue', edgecolors='none')
ax.scatter(times_ms[writes], lbas[writes], s=write_ms, alpha=0.4, c='red', edgecolors='none')

legend_elements = [
    Line2D([0], [0], marker='o', color='w', markerfacecolor='blue', markersize=3, alpha=0.7,
           label='Read, 8 sect (4 KB)'),
    Line2D([0], [0], marker='o', color='w', markerfacecolor='blue', markersize=8, alpha=0.7,
           label='Read, 1024 sect (512 KB)'),
    Line2D([0], [0], marker='o', color='w', markerfacecolor='red', markersize=3, alpha=0.7,
           label='Write, 8 sect (4 KB)'),
    Line2D([0], [0], marker='o', color='w', markerfacecolor='red', markersize=8, alpha=0.7,
           label='Write, 1024 sect (512 KB)'),
]
ax.set_xlabel('Time (ms)', fontsize=12)
ax.set_ylabel('LBA', fontsize=12)
ax.set_title(f'OPT-7B 512tok Cache Drop Trace — {reads.sum()} reads, {writes.sum()} writes', fontsize=14)
ax.legend(handles=legend_elements, fontsize=9)
ax.grid(True, alpha=0.3)

plt.tight_layout()
plt.savefig('traces/realtraces/trace_opt_7b_512tok_cache_drop_plot.png', dpi=150)
print('Plot saved.')
print(f'Total requests: {len(times)}, Reads: {reads.sum()}, Writes: {writes.sum()}')
print(f'Time range: {times_ms.min():.2f} - {times_ms.max():.2f} ms')
print(f'LBA range: {lbas.min()} - {lbas.max()}')