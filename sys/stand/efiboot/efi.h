/*
 * Minimal UEFI definitions: just the tables and protocols the Inix loader
 * uses.  Names follow the UEFI specification so they are easy to look up.
 * Unused function slots are declared as plain pointers to keep the layout.
 */
#ifndef _STAND_EFIBOOT_EFI_H_
#define _STAND_EFIBOOT_EFI_H_

#include <stddef.h>
#include <stdint.h>

#if defined(__x86_64__)
#define EFIAPI __attribute__((ms_abi))
#else
#define EFIAPI
#endif

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;

#define EFI_ERROR_BIT        (1ull << 63)
#define EFI_ERROR(s)         (((s) & EFI_ERROR_BIT) != 0)
#define EFI_SUCCESS          0
#define EFI_LOAD_ERROR       (EFI_ERROR_BIT | 1)
#define EFI_UNSUPPORTED      (EFI_ERROR_BIT | 3)
#define EFI_BUFFER_TOO_SMALL (EFI_ERROR_BIT | 5)
#define EFI_NOT_FOUND        (EFI_ERROR_BIT | 14)

typedef struct {
	uint32_t data1;
	uint16_t data2, data3;
	uint8_t  data4[8];
} EFI_GUID;

typedef struct {
	uint64_t signature;
	uint32_t revision;
	uint32_t header_size;
	uint32_t crc32;
	uint32_t reserved;
} EFI_TABLE_HEADER;

/* ------------------------------------------------------------- memory */

enum {
	EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData,
	EfiBootServicesCode, EfiBootServicesData, EfiRuntimeServicesCode,
	EfiRuntimeServicesData, EfiConventionalMemory, EfiUnusableMemory,
	EfiACPIReclaimMemory, EfiACPIMemoryNVS, EfiMemoryMappedIO,
	EfiMemoryMappedIOPortSpace, EfiPalCode, EfiPersistentMemory,
};

enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };

typedef struct efi_memory_descriptor {
	uint32_t type;
	uint32_t pad;
	uint64_t physical_start;
	uint64_t virtual_start;
	uint64_t number_of_pages;
	uint64_t attribute;
} EFI_MEMORY_DESCRIPTOR;

/* -------------------------------------------------------- text output */

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
	void *reset;
	EFI_STATUS (EFIAPI *output_string)(struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self,
					   const CHAR16 *str);
} EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

/* ------------------------------------------------------- boot services */

typedef struct {
	EFI_TABLE_HEADER hdr;
	void *raise_tpl;
	void *restore_tpl;
	EFI_STATUS (EFIAPI *allocate_pages)(int type, int mem_type, UINTN pages,
					    uint64_t *memory);
	EFI_STATUS (EFIAPI *free_pages)(uint64_t memory, UINTN pages);
	EFI_STATUS (EFIAPI *get_memory_map)(UINTN *size, EFI_MEMORY_DESCRIPTOR *map,
					    UINTN *key, UINTN *desc_size,
					    uint32_t *desc_version);
	EFI_STATUS (EFIAPI *allocate_pool)(int mem_type, UINTN size, void **buf);
	EFI_STATUS (EFIAPI *free_pool)(void *buf);
	void *create_event;
	void *set_timer;
	void *wait_for_event;
	void *signal_event;
	void *close_event;
	void *check_event;
	void *install_protocol_interface;
	void *reinstall_protocol_interface;
	void *uninstall_protocol_interface;
	EFI_STATUS (EFIAPI *handle_protocol)(EFI_HANDLE handle, const EFI_GUID *proto,
					     void **iface);
	void *reserved;
	void *register_protocol_notify;
	void *locate_handle;
	void *locate_device_path;
	void *install_configuration_table;
	void *load_image;
	void *start_image;
	void *exit;
	void *unload_image;
	EFI_STATUS (EFIAPI *exit_boot_services)(EFI_HANDLE image, UINTN map_key);
	void *get_next_monotonic_count;
	EFI_STATUS (EFIAPI *stall)(UINTN microseconds);
	EFI_STATUS (EFIAPI *set_watchdog_timer)(UINTN timeout, uint64_t code,
						UINTN size, CHAR16 *data);
	void *connect_controller;
	void *disconnect_controller;
	void *open_protocol;
	void *close_protocol;
	void *open_protocol_information;
	void *protocols_per_handle;
	EFI_STATUS (EFIAPI *locate_handle_buffer)(int search_type, const EFI_GUID *proto,
						  void *key, UINTN *count, EFI_HANDLE **handles);
	EFI_STATUS (EFIAPI *locate_protocol)(const EFI_GUID *proto, void *registration,
					     void **iface);
} EFI_BOOT_SERVICES;

#define ByProtocol 2                    /* locate_handle_buffer's search type */

/* --------------------------------------------------- runtime services */

typedef struct {
	uint16_t year;                  /* 1900 - 9999 */
	uint8_t month, day, hour, minute, second, pad1;
	uint32_t nanosecond;
	int16_t time_zone;              /* minutes: local = UTC - time_zone; 2047: unknown */
	uint8_t daylight, pad2;
} EFI_TIME;

#define EFI_UNSPECIFIED_TIMEZONE 2047

/* Only the first service is used. */
typedef struct {
	EFI_TABLE_HEADER hdr;
	EFI_STATUS (EFIAPI *get_time)(EFI_TIME *time, void *capabilities);
} EFI_RUNTIME_SERVICES;

/* ------------------------------------------------------- system table */

typedef struct {
	EFI_GUID vendor_guid;
	void    *vendor_table;
} EFI_CONFIGURATION_TABLE;

typedef struct {
	EFI_TABLE_HEADER hdr;
	CHAR16 *firmware_vendor;
	uint32_t firmware_revision;
	EFI_HANDLE console_in_handle;
	void *con_in;
	EFI_HANDLE console_out_handle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con_out;
	EFI_HANDLE standard_error_handle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *std_err;
	EFI_RUNTIME_SERVICES *runtime_services;
	EFI_BOOT_SERVICES *boot_services;
	UINTN number_of_table_entries;
	EFI_CONFIGURATION_TABLE *configuration_table;
} EFI_SYSTEM_TABLE;

/* ------------------------------------------------------------ protocols */

#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
	{ 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID \
	{ 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_DEVICE_PATH_PROTOCOL_GUID \
	{ 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_FILE_INFO_GUID \
	{ 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
	{ 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }
#define EFI_ACPI_20_TABLE_GUID \
	{ 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } }
#define EFI_ACPI_10_TABLE_GUID \
	{ 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } }

typedef struct {
	uint32_t revision;
	EFI_HANDLE parent_handle;
	EFI_SYSTEM_TABLE *system_table;
	EFI_HANDLE device_handle;
	void *file_path;
	void *reserved;
	uint32_t load_options_size;
	void *load_options;
	void *image_base;
	uint64_t image_size;
	int image_code_type;
	int image_data_type;
	void *unload;
} EFI_LOADED_IMAGE_PROTOCOL;

/* A device path: nodes, each starting so, up to one of type END. */
typedef struct {
	uint8_t type, subtype;
	uint8_t length[2];              /* of the node, header included */
} EFI_DEVICE_PATH_PROTOCOL;

#define DP_END                  0x7f
#define DP_MEDIA                0x04
#define  DP_MEDIA_HARD_DRIVE    0x01

/* A partition (DP_MEDIA, DP_MEDIA_HARD_DRIVE). */
typedef struct {
	EFI_DEVICE_PATH_PROTOCOL header;
	uint32_t partition;
	uint64_t start, size;
	uint8_t signature[16];
	uint8_t mbr_type;               /* 2: GPT */
	uint8_t signature_type;         /* 2: signature is the partition's GUID */
} __attribute__((packed)) HARDDRIVE_DEVICE_PATH;

#define EFI_FILE_MODE_READ 1ull

typedef struct EFI_FILE_PROTOCOL {
	uint64_t revision;
	EFI_STATUS (EFIAPI *open)(struct EFI_FILE_PROTOCOL *self,
				  struct EFI_FILE_PROTOCOL **out, const CHAR16 *name,
				  uint64_t mode, uint64_t attributes);
	EFI_STATUS (EFIAPI *close)(struct EFI_FILE_PROTOCOL *self);
	void *delete_;
	EFI_STATUS (EFIAPI *read)(struct EFI_FILE_PROTOCOL *self, UINTN *size, void *buf);
	void *write;
	void *get_position;
	void *set_position;
	EFI_STATUS (EFIAPI *get_info)(struct EFI_FILE_PROTOCOL *self, const EFI_GUID *type,
				      UINTN *size, void *buf);
} EFI_FILE_PROTOCOL;

typedef struct {
	uint64_t size;
	uint64_t file_size;
	uint64_t physical_size;
	uint8_t  times[48];
	uint64_t attribute;
	CHAR16   file_name[];
} EFI_FILE_INFO;

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
	uint64_t revision;
	EFI_STATUS (EFIAPI *open_volume)(struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self,
					 EFI_FILE_PROTOCOL **root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

enum {
	PixelRedGreenBlueReserved8BitPerColor,
	PixelBlueGreenRedReserved8BitPerColor,
	PixelBitMask,
	PixelBltOnly,
};

typedef struct {
	uint32_t version;
	uint32_t horizontal_resolution;
	uint32_t vertical_resolution;
	uint32_t pixel_format;
	uint32_t red_mask, green_mask, blue_mask, reserved_mask;
	uint32_t pixels_per_scan_line;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
	uint32_t max_mode;
	uint32_t mode;
	EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
	UINTN size_of_info;
	uint64_t frame_buffer_base;
	UINTN frame_buffer_size;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *query_mode)(struct EFI_GRAPHICS_OUTPUT_PROTOCOL *self,
					uint32_t mode, UINTN *size,
					EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info);
	EFI_STATUS (EFIAPI *set_mode)(struct EFI_GRAPHICS_OUTPUT_PROTOCOL *self,
				      uint32_t mode);
	void *blt;
	EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

#endif
