/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Usage: compiled only for the symbol check's rejection probe. Never linked. */
char *strcpy(char *destination, const char *source)
{
    (void)source;
    return destination;
}
