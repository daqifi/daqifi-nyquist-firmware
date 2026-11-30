# stubs/diskio_1234

Just enough of FatFs, the Harmony media manager, FreeRTOS, `sys/kmem.h`, the SD
card manager and the SD driver for `test_1234_diskio_crc_cap.c` to compile the
REAL `config/default/system/fs/fat_fs/hardware_access/diskio.c` on the host.
The fakes behind these declarations live in the test file, which records every
`SYS_FS_MEDIA_MANAGER_SectorWrite` request.
