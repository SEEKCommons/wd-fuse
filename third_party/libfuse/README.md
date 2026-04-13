This directory vendors the public libfuse headers needed to build `wd-fuse` in environments that expose the runtime library but not the development package.

Source:

- project: `libfuse`
- upstream: `https://github.com/libfuse/libfuse`
- version: `fuse-3.17.2`

Vendored headers:

- `include/fuse3/fuse.h`
- `include/fuse3/fuse_common.h`
- `include/fuse3/fuse_kernel.h`
- `include/fuse3/fuse_log.h`
- `include/fuse3/fuse_opt.h`

`include/fuse3/libfuse_config.h` is a minimal public config header derived from libfuse's generated public configuration for the same version.
