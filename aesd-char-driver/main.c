/**
 * @file aesdchar.c
 * @brief Functions and data related to the AESD char driver implementation
 *
 * Based on the implementation of the "scull" device driver, found in
 * Linux Device Drivers example code.
 *
 * @author Dan Walkes
 * @date 2019-10-22
 * @copyright Copyright (c) 2019
 *
 */

#include <linux/slab.h>     // for kmalloc, krealloc, kfree
#include <linux/uaccess.h>  // for copy_from_user, copy_to_user
#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h> // file_operations
#include "aesdchar.h"
int aesd_major =   0; // use dynamic major
int aesd_minor =   0;

MODULE_AUTHOR("Your Name Here"); /** TODO: fill in your name **/
MODULE_LICENSE("Dual BSD/GPL");

struct aesd_dev aesd_device;

int aesd_open(struct inode *inode, struct file *filp)
{

    struct aesd_dev *dev; // Pointer to the custom device structure

    PDEBUG("open");
    /**
     * TODO: handle open
     */

    // Use container_of to get the pointer to the aesd_dev structure
    // based on the generic cdev pointer inside the inode
    dev = container_of(inode->i_cdev, struct aesd_dev, cdev);

    // Stores it in the file pointer's private_data so read() and write() can easily find it.
    filp->private_data = dev;
    return 0;
}

int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    /**
     * TODO: handle release
     */
    return 0;
}

ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
                loff_t *f_pos)
{
    ssize_t retval = 0;
    struct aesd_dev *dev = filp->private_data; // Grabs the device structure
    struct aesd_buffer_entry *read_entry = NULL;
    size_t entry_offset_byte = 0;
    size_t bytes_to_read = 0;

    PDEBUG("read %zu bytes with offset %lld",count,*f_pos);
    /**
     * TODO: handle read
     */

    //To ensure valid pointers
    if (!dev || !buf || !f_pos) {
        return -EFAULT;
    }

    // Lock the mutex
    if (mutex_lock_interruptible(&dev->lock)) {
        return -ERESTARTSYS;
    }

    // Find the exact entry and offset based on the current f_pos
    read_entry = aesd_circular_buffer_find_entry_offset_for_fpos(&dev->circular_buffer, *f_pos, &entry_offset_byte);

    // If NULL back, it means f_pos has gone past the end of all available data
    // This is EOF, hence, Return 0
    if (read_entry == NULL) {
        retval = 0;
        goto out_unlock; // Safe exit
    }

    // Calculates how much can be read from this specific entry
    // Total size of the entry minus where its currently starting
    bytes_to_read = read_entry->size - entry_offset_byte;
    
    // following count argument
    if (bytes_to_read > count) {
        bytes_to_read = count;
    }

    
    // Safely copies the data from Kernel Space back up to User Space
    if (copy_to_user(buf, read_entry->buffptr + entry_offset_byte, bytes_to_read)) {
        retval = -EFAULT;
        goto out_unlock;
    }

    // Updates the file position pointer so the next read starts exactly where it was left off 
    *f_pos += bytes_to_read;
    
    // Returns the exact number of bytes that were successfully sent back
    retval = bytes_to_read;

out_unlock:
    // Unlock mutex here
    mutex_unlock(&dev->lock);


    return retval;
}

ssize_t aesd_write(struct file *filp, const char __user *buf, size_t count,
                loff_t *f_pos)
{
    ssize_t retval = -ENOMEM;

    struct aesd_dev *dev = filp->private_data; // Grab our device structure
    char *write_data = NULL;
    const char *overwritten_entry = NULL;

    PDEBUG("write %zu bytes with offset %lld",count,*f_pos);
    /**
     * TODO: handle write
     */

    // to  ensure valid pointers
    if (!dev || !buf) {
        return -EFAULT;
    }

    // Lock the mutex, modifying shared state (partial_entry and the buffer)
    if (mutex_lock_interruptible(&dev->lock)) {
        return -ERESTARTSYS; // The user interrupted  (Ctrl+C) while waiting for the lock
    }

    // Dynamic Memory Allocation
    // krealloc is used here to handle to two following points below:
    // If dev->partial_entry.buffptr is NULL, it acts exactly like kmalloc
    // If it already has data, it resizes the block and copies the old data over
    write_data = krealloc(dev->partial_entry.buffptr, dev->partial_entry.size + count, GFP_KERNEL);

    if (!write_data) {
        retval = -ENOMEM;
        goto out_unlock; // Jump down to safely unlock before returning
    }

    // Updates the struct to point to the new, larger memory block
    dev->partial_entry.buffptr = write_data;


    // Safely pull the data across the boundary from User Space into Kernel Space
    // offsets the destination by partial_entry.size to append instead of overwriting
    if (copy_from_user((char *)(dev->partial_entry.buffptr + dev->partial_entry.size), buf, count)) {
        retval = -EFAULT;
        goto out_unlock;
    }

    // Update the total size of unwritten packet
    dev->partial_entry.size += count;
    retval = count; // Successfully processed 'count' bytes

    // Checks if the packet is complete (looking for the '\n' character)
    if (memchr(dev->partial_entry.buffptr, '\n', dev->partial_entry.size) != NULL) {
        
        // Packet is complete, push it into the circular buffer.
        overwritten_entry = aesd_circular_buffer_add_entry(&dev->circular_buffer, &dev->partial_entry);

        // Prevent kernel memory leakes a this point
        // If the buffer was full, the custom add_entry returns the pointer to the old data.
        if (overwritten_entry != NULL) {
            kfree(overwritten_entry);
        }

        // Reset the partial entry state so the next write starts fresh
        dev->partial_entry.buffptr = NULL;
        dev->partial_entry.size = 0;
    }

out_unlock:
    // Give the key back
    mutex_unlock(&dev->lock);

    return retval;
}
struct file_operations aesd_fops = {
    .owner =    THIS_MODULE,
    .read =     aesd_read,
    .write =    aesd_write,
    .open =     aesd_open,
    .release =  aesd_release,
};

static int aesd_setup_cdev(struct aesd_dev *dev)
{
    int err, devno = MKDEV(aesd_major, aesd_minor);

    cdev_init(&dev->cdev, &aesd_fops);
    dev->cdev.owner = THIS_MODULE;
    dev->cdev.ops = &aesd_fops;
    err = cdev_add (&dev->cdev, devno, 1);
    if (err) {
        printk(KERN_ERR "Error %d adding aesd cdev", err);
    }
    return err;
}



int aesd_init_module(void)
{
    dev_t dev = 0;
    int result;
    result = alloc_chrdev_region(&dev, aesd_minor, 1,
            "aesdchar");
    aesd_major = MAJOR(dev);
    if (result < 0) {
        printk(KERN_WARNING "Can't get major %d\n", aesd_major);
        return result;
    }
    memset(&aesd_device,0,sizeof(struct aesd_dev));

    /**
     * TODO: initialize the AESD specific portion of the device
     */

    // Initialize the mutex lock
    mutex_init(&aesd_device.lock);

    // Initialize the circular buffer
    aesd_circular_buffer_init(&aesd_device.circular_buffer);

    result = aesd_setup_cdev(&aesd_device);

    if( result ) {
        unregister_chrdev_region(dev, 1);
    }
    return result;

}

void aesd_cleanup_module(void)
{
    dev_t devno = MKDEV(aesd_major, aesd_minor);
    uint8_t index;
    struct aesd_buffer_entry *entry;
   
    cdev_del(&aesd_device.cdev);

    /**
     * TODO: cleanup AESD specific poritions here as necessary
     */

    // Free any unterminated partial command that was waiting for a '\n'
    if (aesd_device.partial_entry.buffptr != NULL) {
        kfree(aesd_device.partial_entry.buffptr);
    }

    // Free all valid entries remaining in the circular buffer
    // Attribution - Using the macro provided by prof Dan Walkes in aesd-circular-buffer.h
    AESD_CIRCULAR_BUFFER_FOREACH(entry, &aesd_device.circular_buffer, index) {
        if (entry->buffptr != NULL) {
            kfree(entry->buffptr);
        }
    }

    // Destroy the mutex
    mutex_destroy(&aesd_device.lock);


    unregister_chrdev_region(devno, 1);
}



module_init(aesd_init_module);
module_exit(aesd_cleanup_module);
