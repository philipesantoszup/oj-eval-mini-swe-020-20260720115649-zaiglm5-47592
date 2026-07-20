#include <stdlib.h>
#include "buddy.h"

#define NULL ((void *)0)
#define PAGE_SIZE 4096
#define MAX_RANK 16

// Global state
static void *base_addr = NULL;
static int total_pages = 0;
static char *page_rank = NULL;  // rank of each 4K page (-rank if allocated, positive rank if free)
static int free_counts[MAX_RANK + 1];  // free blocks for each rank

// Helper: get page index from address
static int get_page_idx(void *p) {
    if (p == NULL) return -EINVAL;
    unsigned long offset = (unsigned long)p - (unsigned long)base_addr;
    if (offset % PAGE_SIZE != 0) return -EINVAL;
    int idx = offset / PAGE_SIZE;
    if (idx < 0 || idx >= total_pages) return -EINVAL;
    return idx;
}

// Helper: check if address is valid
static int is_valid_addr(void *p) {
    if (p == NULL) return 0;
    unsigned long offset = (unsigned long)p - (unsigned long)base_addr;
    if (offset % PAGE_SIZE != 0) return 0;
    int idx = offset / PAGE_SIZE;
    return (idx >= 0 && idx < total_pages);
}

int init_page(void *p, int pgcount) {
    base_addr = p;
    total_pages = pgcount;
    
    // Allocate metadata
    page_rank = (char *)malloc(pgcount * sizeof(char));
    if (page_rank == NULL) return -EINVAL;
    
    // Initialize all free counts
    for (int i = 0; i <= MAX_RANK; i++) {
        free_counts[i] = 0;
    }
    
    // Initialize all pages
    // We need to create largest possible blocks starting from page 0
    int idx = 0;
    while (idx < pgcount) {
        int remaining = pgcount - idx;
        // Find largest block_size power of 2 that fits in remaining AND is aligned
        // Block at idx must satisfy: idx % block_size == 0
        int block_size = 1;
        int block_rank = 1;
        
        // Try to increase block size if possible
        while (block_size * 2 <= remaining && (idx % (block_size * 2)) == 0 && block_rank < MAX_RANK) {
            block_size *= 2;
            block_rank++;
        }
        
        // Mark all pages in this block as free with this rank
        for (int j = 0; j < block_size; j++) {
            page_rank[idx + j] = block_rank;
        }
        free_counts[block_rank]++;
        idx += block_size;
    }
    
    return OK;
}

void *alloc_pages(int rank) {
    if (rank < 1 || rank > MAX_RANK) return ERR_PTR(-EINVAL);
    
    // Need a block of size 2^(rank-1) pages
    int block_size = 1 << (rank - 1);
    
    // Find a free block of this rank, or split larger ones
    if (free_counts[rank] == 0) {
        // Find a larger block to split
        int found_rank = rank + 1;
        while (found_rank <= MAX_RANK && free_counts[found_rank] == 0) {
            found_rank++;
        }
        if (found_rank > MAX_RANK) return ERR_PTR(-ENOSPC);
        
        // Split blocks until we have one of the required rank
        while (found_rank > rank) {
            // Find a block of found_rank to split
            int found_idx = -1;
            for (int i = 0; i < total_pages; i++) {
                if (page_rank[i] == found_rank) {
                    found_idx = i;
                    break;
                }
            }
            if (found_idx == -1) return ERR_PTR(-ENOSPC);  // Should not happen
            
            // Split it into two halves
            free_counts[found_rank]--;
            int half_size = 1 << (found_rank - 2);
            page_rank[found_idx] = found_rank - 1;
            page_rank[found_idx + half_size] = found_rank - 1;
            free_counts[found_rank - 1] += 2;
            found_rank--;
        }
    }
    
    // Now we should have a free block of the required rank
    if (free_counts[rank] == 0) return ERR_PTR(-ENOSPC);
    
    // Find and allocate it - find first free block with this rank
    int alloc_idx = -1;
    for (int i = 0; i < total_pages; i++) {
        if (page_rank[i] == rank) {
            alloc_idx = i;
            break;
        }
    }
    if (alloc_idx == -1) return ERR_PTR(-ENOSPC);  // Should not happen
    
    // Allocate: mark all pages as allocated (negative rank)
    free_counts[rank]--;
    for (int j = 0; j < block_size; j++) {
        page_rank[alloc_idx + j] = -rank;  // Negative means allocated
    }
    
    return (void *)((char *)base_addr + alloc_idx * PAGE_SIZE);
}

int return_pages(void *p) {
    if (!is_valid_addr(p)) return -EINVAL;
    
    int idx = get_page_idx(p);
    if (idx < 0) return -EINVAL;
    
    if (page_rank[idx] <= 0) {
        // Either allocated (negative) or invalid
        if (page_rank[idx] >= 0) return -EINVAL;  // Already free or uninit
    }
    
    int rank = -page_rank[idx];  // Get the rank (stored as negative)
    
    if (rank <= 0 || rank > MAX_RANK) return -EINVAL;  // Not allocated or already freed
    
    int block_size = 1 << (rank - 1);
    
    // Verify this is the start of a block (all pages should have -rank)
    for (int j = 0; j < block_size; j++) {
        if (page_rank[idx + j] != -rank) return -EINVAL;
    }
    
    // Mark all pages as free with current rank
    for (int j = 0; j < block_size; j++) {
        page_rank[idx + j] = rank;
    }
    free_counts[rank]++;
    
    // Try to merge with buddy
    while (rank < MAX_RANK) {
        block_size = 1 << (rank - 1);
        int buddy_idx;
        
        // Find buddy: if (idx/block_size) is even, buddy is idx+block_size, else idx-block_size
        if ((idx / block_size) % 2 == 0) {
            buddy_idx = idx + block_size;
        } else {
            buddy_idx = idx - block_size;
        }
        
        // Check if buddy is valid and free with same rank
        if (buddy_idx < 0 || buddy_idx >= total_pages) break;
        if (buddy_idx + block_size > total_pages) break;
        
        // Check if buddy's first page has the same rank
        if (page_rank[buddy_idx] != rank) break;  // Buddy not free or different rank
        
        // Verify buddy block is fully free
        int buddy_free = 1;
        for (int j = 0; j < block_size; j++) {
            if (page_rank[buddy_idx + j] != rank) {
                buddy_free = 0;
                break;
            }
        }
        if (!buddy_free) break;
        
        // Merge
        free_counts[rank] -= 2;  // Remove both blocks
        rank++;
        int merged_size = 1 << (rank - 1);
        free_counts[rank]++;
        
        // Update page_rank for merged block
        int merged_idx = (idx < buddy_idx) ? idx : buddy_idx;
        for (int j = 0; j < merged_size; j++) {
            page_rank[merged_idx + j] = rank;
        }
        idx = merged_idx;
    }
    
    return OK;
}

int query_ranks(void *p) {
    if (!is_valid_addr(p)) return -EINVAL;
    
    int idx = get_page_idx(p);
    if (idx < 0) return -EINVAL;
    
    int r = page_rank[idx];
    
    if (r > 0) {
        // Free page, return its rank
        return r;
    } else if (r < 0) {
        // Allocated page, return its rank (positive value)
        return -r;
    }
    
    return -EINVAL;  // Should not happen
}

int query_page_counts(int rank) {
    if (rank < 1 || rank > MAX_RANK) return -EINVAL;
    return free_counts[rank];
}
