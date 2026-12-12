/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
static __thread unsigned int io_depth;
static __thread int io_error;
void gpud_platform_io_begin(void)
{
    if (!io_depth) io_error=0;
    io_depth++;
}
int gpud_platform_io_end(void)
{
    if (!io_depth) {
        fprintf(stderr,"pie-gpud: MMIO scope depth=%u expected positive\n",io_depth);
        abort();
    }
    io_depth--;
    return io_error;
}
int gpud_platform_io_status(void) { return io_depth?io_error:0; }
int gpud_platform_io_fail(int error)
{
    if (!io_depth) return 0;
    if (error && !io_error) io_error=error;
    return 1;
}
