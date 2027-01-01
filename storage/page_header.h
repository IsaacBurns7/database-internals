#pragma once
#include "common/types.h"
#include <cstddef>
#include <cstdint>
#include <type_traits>

enum PageType: uint8_t{ 
	// master, //custom impl 
	INTERNAL_PAGE,
	LEAF_PAGE,
	// freelist, //tracks empty pages 
	// overflow //for like 10KB strings  
};

//first bytes of every page the BPM manages, whatever the page's own format is
//metadata page 0 and freelist pages bypass the BPM, so they don't have one
struct PageHeader {
    lsn_t     lsn;          //  0  last log record that changed this page; 0 = never logged
    page_id_t page_id;      //  8
    uint32_t  check_sum;    // 12
    PageType  page_type;    // 16
    uint8_t   reserved[7];  // 17
};                          // 24

static_assert(sizeof(PageHeader) == 24 && alignof(PageHeader) == 8);
static_assert(offsetof(PageHeader, lsn) == 0 && offsetof(PageHeader, page_type) == 16);
static_assert(std::is_trivially_copyable_v<PageHeader>);
static_assert(std::has_unique_object_representations_v<PageHeader>); // no padding → deterministic checksum
