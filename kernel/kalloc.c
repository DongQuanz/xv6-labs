// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

struct {
  struct spinlock lock;
  int count[PHYSTOP / PGSIZE]; // số lượng tiến trình trỏ tới từng frame trong RAM
} refcnt;

void
incref(uint64 pa)
{
  if(pa >= PHYSTOP)
    panic("incref");
  acquire(&refcnt.lock);
  refcnt.count[pa / PGSIZE]++; // khi có tiến trình mới chỉ vào pa thì tăng count của frame tương ứng lên 1
  release(&refcnt.lock);
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  initlock(&refcnt.lock, "refcnt"); // khởi tạo lock cho refcnt
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE){
    refcnt.count[(uint64)p / PGSIZE] = 1; // đặt giá trị sẵn để kfree không báo lỗi sau khi trừ đi 1
    kfree(p);
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Giảm refcount của frame và giải phóng nếu không còn tiến trình nào dùng
  acquire(&refcnt.lock);
  if(refcnt.count[(uint64)pa / PGSIZE] <= 0)
    panic("kfree: refcount");
  int c = --refcnt.count[(uint64)pa / PGSIZE];
  release(&refcnt.lock);

  if(c > 0)
    return;

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if(r){
    memset((char*)r, 5, PGSIZE); // fill with junk
    acquire(&refcnt.lock);
    refcnt.count[(uint64)r / PGSIZE] = 1;
    release(&refcnt.lock);
  }
  return (void*)r;
}
