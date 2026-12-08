/* ACPI table access. */
#ifndef _DEV_ACPI_ACPIVAR_H_
#define _DEV_ACPI_ACPIVAR_H_

#include <dev/acpi/acpireg.h>

/* Locate and map the system description tables.  Returns false without ACPI. */
bool acpi_init(void);

/* The index'th table with the given signature, or NULL. */
const struct acpi_table_header *acpi_find_table(const char sig[4], int index);

/*
 * The PM1 sleep type values of a sleep state ("_S5_" is soft off), found
 * by looking for its package in the DSDT; false if it is not there.
 */
bool acpi_sleep_type(const char name[4], uint8_t *typa, uint8_t *typb);

#endif
