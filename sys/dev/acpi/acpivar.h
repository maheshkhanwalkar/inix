/* ACPI table access. */
#ifndef _DEV_ACPI_ACPIVAR_H_
#define _DEV_ACPI_ACPIVAR_H_

#include <dev/acpi/acpireg.h>

/* Locate and map the system description tables.  Returns false without ACPI. */
bool acpi_init(void);

/* The index'th table with the given signature, or NULL. */
const struct acpi_table_header *acpi_find_table(const char sig[4], int index);

#endif
