/* Copyright (c) 2010: Michal Kottman
   from https://github.com/mkottman/acpi_call
*/

/*
 * Result buffer shared with the /proc/acpi/legion_power_call debug
 * interface in legion-wmi-power.c.
 */

#define BUFFER_SIZE 256

static char result_buffer[BUFFER_SIZE];
