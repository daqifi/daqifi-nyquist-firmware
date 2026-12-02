Stubs for `test_btl_reset_vector_last.c`, which compiles the REAL bootloader
`nvm.c` on the host (through `test_btl_rvl_nvm_uut.c`). They go first on the
include path, so they replace the vendored Harmony/XC32 headers nvm.c names;
`nvm.h` and `system_config.h` are the bootloader's own.

- `peripheral/nvm/plib_nvm.h`: the NVM PLIB calls nvm.c makes, declared here
  and defined in the UUT, which applies each operation to a fake flash array.
- `peripheral/int/plib_int.h`: interrupt save/restore, no-ops.
- `system/devcon/sys_devcon.h`: empty; nvm.c includes it and uses nothing.
- `sys/kmem.h`: KSEG address macros. `PA_TO_KVA0` keeps the real numeric
  KSEG0 address, because nvm.c compares it against `APP_FLASH_BASE_ADDRESS`;
  `PA_TO_KVA1` (nvm.c's read-back) returns a host pointer into the fake flash.
