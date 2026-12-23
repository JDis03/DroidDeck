#!/usr/bin/env python3
# GL buffer churn the way Project DIVA AFT / Half-Life stream vertex data through Zink (player logs 2026-11-27: the GL
# thread waited 3725 ms in 10 s on 44740 vkCreateBuffer round trips): Zink makes a new VkBuffer for every orphan
# (glBufferData with the same size on a buffer the frame's draws still use) and for every staging write into a busy buffer.
#   glorphan.py <mode> <draws> <frames> [out.bin]
#     mode  none      one buffer written once, drawn <draws> times a frame: no churn (control)
#           orphan    per draw: glBufferData(same size, NULL) + glBufferSubData + draw (the DIVA / streaming-VBO idiom)
#           subdata   per draw: glBufferSubData into the buffer the previous draw used, then draw (busy staging write)
# Each frame ends with glFlush and a fence; the CPU waits for the fence two frames back (a swap's throttle).
# Prints "RESULT ok ... crc=C pid=P" (crc of the last frame's pixels; pid: the server's work line). Compatibility GL 2.1, EGL surfaceless, FBO.
import ctypes, ctypes.util, os, struct, sys, time, zlib

mode, draws, frames = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
assert mode in ("none", "orphan", "subdata"), mode
egl = ctypes.CDLL(ctypes.util.find_library("EGL") or "libEGL.so.1")
gl = ctypes.CDLL(ctypes.util.find_library("GL") or "libGL.so.1")
P = ctypes.c_void_p
egl.eglGetProcAddress.restype = P
egl.eglGetProcAddress.argtypes = [ctypes.c_char_p]
gpd = ctypes.CFUNCTYPE(P, ctypes.c_int, P, P)(egl.eglGetProcAddress(b"eglGetPlatformDisplayEXT"))
for f, a in (("eglInitialize", [P, P, P]), ("eglChooseConfig", [P, P, P, ctypes.c_int, P]), ("eglCreateContext", [P, P, P, P]),
             ("eglMakeCurrent", [P, P, P, P])):
    getattr(egl, f).argtypes = a
egl.eglCreateContext.restype = P
d = gpd(0x31DD, None, None)  # EGL_PLATFORM_SURFACELESS_MESA
assert egl.eglInitialize(d, None, None), "eglInitialize"
assert egl.eglBindAPI(0x30A2), "eglBindAPI(OpenGL)"
attrs = (ctypes.c_int * 5)(0x3033, 0, 0x3040, 0x8, 0x3038)
cfg = P(); n = ctypes.c_int()
assert egl.eglChooseConfig(d, attrs, ctypes.byref(cfg), 1, ctypes.byref(n)) and n.value, "config"
cattrs = (ctypes.c_int * 7)(0x3098, 2, 0x30FB, 1, 0x30FD, 2, 0x3038)  # 2.1 compatibility
ctx = egl.eglCreateContext(d, cfg, None, cattrs)
assert ctx and egl.eglMakeCurrent(d, None, None, ctx), "no GL 2.1 context"
gl.glGetString.restype = ctypes.c_char_p
print("renderer:", gl.glGetString(0x1F01).decode(), "|", gl.glGetString(0x1F02).decode())
gl.glClearColor.argtypes = [ctypes.c_float] * 4
gl.glOrtho.argtypes = [ctypes.c_double] * 6
gl.glColor4f.argtypes = [ctypes.c_float] * 4
gl.glBufferData.argtypes = [ctypes.c_uint, ctypes.c_ssize_t, P, ctypes.c_uint]
gl.glBufferSubData.argtypes = [ctypes.c_uint, ctypes.c_ssize_t, ctypes.c_ssize_t, P]
gl.glVertexPointer.argtypes = [ctypes.c_int, ctypes.c_uint, ctypes.c_int, P]
fence_sync = ctypes.CFUNCTYPE(P, ctypes.c_uint, ctypes.c_uint)(egl.eglGetProcAddress(b"glFenceSync"))
client_wait = ctypes.CFUNCTYPE(ctypes.c_uint, P, ctypes.c_uint, ctypes.c_uint64)(egl.eglGetProcAddress(b"glClientWaitSync"))
delete_sync = ctypes.CFUNCTYPE(None, P)(egl.eglGetProcAddress(b"glDeleteSync"))

W, H = 640, 480
fbo = ctypes.c_uint(); rb = ctypes.c_uint()
gl.glGenFramebuffers(1, ctypes.byref(fbo)); gl.glBindFramebuffer(0x8D40, fbo)
gl.glGenRenderbuffers(1, ctypes.byref(rb))
gl.glBindRenderbuffer(0x8D41, rb); gl.glRenderbufferStorage(0x8D41, 0x8058, W, H)  # RGBA8
gl.glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb)
assert gl.glCheckFramebufferStatus(0x8D40) == 0x8CD5, "fbo"
gl.glViewport(0, 0, W, H)
gl.glMatrixMode(0x1701); gl.glLoadIdentity(); gl.glOrtho(0, W, H, 0, -1, 1)
gl.glMatrixMode(0x1700); gl.glLoadIdentity()

TRI = 64                       # triangles per draw: 64 * 3 * 3 floats = 2304 bytes, the same size every time
SZ = TRI * 3 * 3 * 4
def verts(k):                  # draw k's data: a row of small triangles at a height of its own
    out = []
    y = (k * 7) % (H - 12)
    for t in range(TRI):
        x = (t * 10) % (W - 10)
        out += [x, y, 0, x + 8, y, 0, x, y + 8, 0]
    return struct.pack("<%df" % len(out), *out)
data = [verts(k) for k in range(draws)]
bufs = (ctypes.c_uint * 2)()
gl.glGenBuffers(2, bufs)
gl.glEnableClientState(0x8074)  # VERTEX_ARRAY
def bind(b):
    gl.glBindBuffer(0x8892, b)
    gl.glVertexPointer(3, 0x1406, 0, None)
bind(bufs[0])
gl.glBufferData(0x8892, SZ, data[0], 0x88E0)  # STREAM_DRAW
bind(bufs[1])
gl.glBufferData(0x8892, SZ, data[0], 0x88E0)

syncs = []
t0 = time.monotonic()
for frame in range(frames):
    gl.glClearColor(0.1, 0.1, 0.12, 1); gl.glClear(0x4000)
    for k in range(draws):
        gl.glColor4f(0.2 + 0.8 * ((k * 5) % 11) / 11, 0.5, 0.9 - 0.8 * (k % 7) / 7, 1)
        if mode == "none":
            bind(bufs[0])
        elif mode == "orphan":
            bind(bufs[0])
            gl.glBufferData(0x8892, SZ, None, 0x88E0)            # orphan: same size, new storage
            gl.glBufferSubData(0x8892, 0, SZ, data[k])
        else:
            bind(bufs[k & 1])                               # write into the buffer drawn two draws ago, still in the batch
            gl.glBufferSubData(0x8892, 0, SZ, data[k])
        gl.glDrawArrays(0x0004, 0, TRI * 3)
    gl.glFlush()
    syncs.append(fence_sync(0x9117, 0))
    if len(syncs) > 2:
        s = syncs.pop(0)
        client_wait(s, 1, 10 * 10**9)
        delete_sync(s)
gl.glFinish()
dt = time.monotonic() - t0
out = ctypes.create_string_buffer(W * H * 4)
gl.glReadPixels(0, 0, W, H, 0x1908, 0x1401, out)
err = gl.glGetError()
if len(sys.argv) > 4:
    open(sys.argv[4], "wb").write(out.raw)
print("RESULT %s mode=%s draws=%d frames=%d ms_per_frame=%.1f crc=%08x glerror=0x%x pid=%d" %
      ("ok" if err == 0 else "WRONG", mode, draws, frames, dt * 1000 / frames, zlib.crc32(out.raw), err, os.getpid()))
