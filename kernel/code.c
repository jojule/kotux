// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/pagemap.h>
#include <linux/magic.h>
#include <asm/current.h>

extern pte_t *virt_to_pte(struct mm_struct *, unsigned long);

/*
 * Called within kotux_slice_begin/end with the mapping locked. Only accept
 * unmodified private file pages. A COW page may have the same VMA, offset
 * and first instruction as the original. Name is diagnostic only.
 *
 * 2 = main executable held under Linux's deny_write_access for this mm.
 * 1 = local ext4 file, cache until a writer opens a file identified here.
 * 3 = other clean file page, must compare again at each entry.
 */
static int code_page(struct vm_area_struct *vma, unsigned long addr, const void *host,
		     unsigned long *offset, char *name)
{
	struct mm_struct *mm = current->mm;
	struct file *file;
	struct inode *inode;
	struct page *page;
	pte_t *entry, pte;

	if ((vma->vm_flags & (VM_EXEC | VM_WRITE | VM_SHARED | VM_SPECIAL)) != VM_EXEC)
		return 0;
	file = vma->vm_file;
	if (!file)
		return 0;
	inode = file_inode(file);
	if (!S_ISREG(inode->i_mode))
		return 0;
	/* From here on a new writer of this file invalidates bindings. The bit
	 * lasts as long as the inode, which the mapping holds. Pairs with
	 * get_write_access. */
	if (!test_bit(KOTUX_CODE_MAPPING, &inode->i_mapping->flags))
		set_bit(KOTUX_CODE_MAPPING, &inode->i_mapping->flags);
	smp_mb();
	if (inode_is_open_for_write(inode))
		return 0;
	entry = virt_to_pte(mm, addr);
	if (!entry)
		return 0;
	pte = READ_ONCE(*entry);
	if (!pte_present(pte) || pte_write(pte) ||
	    pfn_to_virt(pte_pfn(pte)) != host)
		return 0;
	page = pte_page(pte);
	if (PageAnon(page) || page_mapping(page) != file->f_mapping)
		return 0;
	if (offset)
		*offset = (vma->vm_pgoff << PAGE_SHIFT) + addr - vma->vm_start;
	if (name) {
		struct dentry *d = file->f_path.dentry;
		spin_lock(&d->d_lock);
		memcpy(name, d->d_name.name, min_t(unsigned int, 31, d->d_name.len));
		spin_unlock(&d->d_lock);
	}
	if (file == rcu_access_pointer(mm->exe_file) &&
	    atomic_read(&inode->i_writecount) < 0)
		return 2;
	return inode->i_sb->s_magic == EXT4_SUPER_MAGIC ? 1 : 3;
}

/* If another thread is changing the mapping, answer 0, as for a page that is
 * not eligible. Its flush will make the client ask again. */
int kotux_code_page(unsigned long addr, const void *host, unsigned long *offset, char *name)
{
	struct vm_area_struct *vma;
	int kind;

	if (addr >= TASK_SIZE)
		return 0;
	vma = lock_vma_under_rcu(current->mm, addr);
	if (!vma)
		return 0;
	kind = code_page(vma, addr, host, offset, name);
	vma_end_read(vma);
	return kind;
}
