import math, struct, sys, time
# paced 1 kHz tone, 16 kHz stereo S16LE, 10 ms blocks
i = 0; t = time.monotonic()
while True:
    blk = b''.join(struct.pack('<hh', v, v) for v in (int(6000 * math.sin(2 * math.pi * 1000 * (i + k) / 16000)) for k in range(160)))
    sys.stdout.buffer.write(blk); sys.stdout.buffer.flush(); i += 160
    t += 0.01; time.sleep(max(0, t - time.monotonic()))
