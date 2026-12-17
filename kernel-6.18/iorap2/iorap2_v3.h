/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SAILBOAT_IORAP2_V3_H
#define _SAILBOAT_IORAP2_V3_H

#include <linux/types.h>

#define IORAP2_V3_START		0xc1084c01U
#define IORAP2_V3_CLEAR		0xc1084c03U
#define IORAP2_V3_FINISH		0xc1084c05U
#define IORAP2_V3_GET_SIZE	0xc1084c07U
#define IORAP2_V3_GET_RECORD	0xc1084c08U
#define IORAP2_V3_GET_VERSION	0x80044c14U
#define IORAP2_V3_VERSION	0x00030000U
#define IORAP2_V3_NAME_BYTES	256
#define IORAP2_V3_PAGE_SHIFT	12

enum iorap2_v3_mode {
	IORAP2_V3_SEQUENTIAL = 0,
	IORAP2_V3_REAL_TIMING = 1,
};

struct iorap2_v3_collect {
	__le32 uid;
	__le32 pid;
	char package[IORAP2_V3_NAME_BYTES];
};

struct iorap2_v3_query {
	__u8 mode;
	__u8 reserved0[3];
	__le32 uid;
	__le32 reserved1;
	char package[IORAP2_V3_NAME_BYTES];
	__le32 reserved2;
	/* The ioctl command encodes 0x108, not this record's size. */
	__le64 total_bytes;
	__le32 file_count;
	__le32 path_bytes;
	__le32 mtime_bytes;
	__le32 range_count;
	__le32 range_bytes;
	__le32 reserved3;
	__u8 payload[];
};

struct iorap2_v3_seq_file {
	__le32 mtime_sec;
	__u8 metadata[20];
	__le32 page_count;
	__le32 reserved0;
	char path[IORAP2_V3_NAME_BYTES];
	__le32 bitmap_words;
	__le32 reserved1;
	__le64 bitmap[];
};

struct iorap2_v3_range {
	__le16 file_index;
	__le16 reserved;
	__le32 first_page;
	__le32 end_page_exclusive;
};

struct iorap2_legacy_key {
	__le32 uid;
	__le32 reserved;
	char package[IORAP2_V3_NAME_BYTES];
};

struct iorap2_legacy_size {
	struct iorap2_legacy_key key;
	__le64 total_bytes;
};

struct iorap2_legacy_record {
	struct iorap2_legacy_key key;
	__le32 file_count;
	__le32 reserved;
	__le64 total_bytes;
	__u8 payload[];
};

struct iorap2_legacy_seq_file {
	__le64 mtime_sec;
	__u8 metadata[16];
	__le32 page_count;
	__le32 reserved0;
	char path[IORAP2_V3_NAME_BYTES];
	__le32 bitmap_words;
	__le32 reserved1;
	__le64 bitmap[];
};

#endif
