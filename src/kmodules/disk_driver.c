#include<stdint.h>
#include "modlib.h"
#include "../kernel/drivers/cpuio.h"
#include "../kernel/shared/string.h"
#include "../kernel/shared/spinlock.h"
#include "disk_driver.h"

#define MODULE_NAME "KIDM"

KOS_MAPI_FP api;

int ata_read(vfile_t *file, uint8_t *ptr, uint64_t offset, uint64_t count);
int ata_write(vfile_t *file, void *ptr, uint64_t offset, uint64_t count);
fileops_t ide_fileops = {
    0,
    0,
    ata_write,
    ata_read,
    0,
    0,
};

/*

Rae, if you're looking at this file again, the time has come.
"Disk operations are inconsistent"
"The OS keeps freezing after a disk operation!"
"Why does it work *sometimes* but not *other times?*"

You're using sti/cli here to try and force "atomicity"

Stop it. It's time to fix it. Implement proper spinlocks you goof.

Even if you're here for something else, It's time for spinlocks. Do it. You know you want to be thread safe.

*/

#define ATA_DATA          0
#define ATA_ERROR         1
#define ATA_FEATURES      1
#define ATA_SECTOR_COUNT  2
#define ATA_SECTOR_NUMBER 3
#define ATA_CYLINDER_LOW  4
#define ATA_CYLINDER_HIGH 5
#define ATA_DRIVE_HEAD    6
#define ATA_STATUS        7
#define ATA_COMMAND       7

#define ATA_LBA_LOW ATA_SECTOR_NUMBER
#define ATA_LBA_MID ATA_CYLINDER_LOW
#define ATA_LBA_HIH ATA_CYLINDER_HIGH

#define ATA_ALT_STATUS + 0
#define ATA_DEVICE_CONTROL + 0
#define ATA_DRIVE_ADDRESS + 1

#define ATA_PRIMARY_BUS 0x1F0
#define ATA_SECONDARY_BUS 0x170

#define ATA_IS_ATA(a) a[0] & 0x8000
#define ATA_GET_SZ28(a) (a[60] | (a[61] << 16))
#define ATA_IS_LBA48(a) (a[83] & (1 << 10))
#define ATA_GET_SZ48L(a) (a[100] | (a[101] << 16))
#define ATA_GET_SZ48H(a) (a[102] | (a[103] << 16))

//is drive busy?
#define ATA_BSY(a) a & 0x80
//Is drive ready?
#define ATA_DRDY(a) a & 0x40
//was there an error during write? 
#define ATA_DWF(a) a & 0x20
//is drive seek complete?
#define ATA_DSC(a) a & 0x10
//is data ready to be transferred?
#define ATA_DRQ(a) a & 0x8
//was data corrected?
#define ATA_CORR(a) a & 0x4
//was there an error?
#define ATA_ERR(a) a & 0x1
//was there a bad block?
#define ATA_BBK(a) a & 0x80
//was there uncorrectable data?
#define ATA_UNC(a) a & 0x40
//mc, whatever that means
#define ATA_MC(a) a & 0x20
//was the sector id not found?
#define ATA_IDNF(a) a & 0x10
//my chemical romance??? in my drive????
#define ATA_MCR(a) a & 0x8
//comman aborted?
#define ATA_ABRT(a) a & 0x4
//track 0 not found
#define ATA_TK0NF(a) a & 0x2
//data address mark not found
#define ATA_AMNF(a) a & 0x1
#define ATA_MASTER 0xa0
#define ATA_SLAVE 0xb0
//commands
#define ATA_CMD_READ_PIO          0x20
#define ATA_CMD_READ_PIO_EXT      0x24
#define ATA_CMD_READ_DMA          0xC8
#define ATA_CMD_READ_DMA_EXT      0x25
#define ATA_CMD_WRITE_PIO         0x30
#define ATA_CMD_WRITE_PIO_EXT     0x34
#define ATA_CMD_WRITE_DMA         0xCA
#define ATA_CMD_WRITE_DMA_EXT     0x35
#define ATA_CMD_CACHE_FLUSH       0xE7
#define ATA_CMD_CACHE_FLUSH_EXT   0xEA
#define ATA_CMD_PACKET            0xA0
#define ATA_CMD_IDENTIFY_PACKET   0xA1
#define ATA_CMD_IDENTIFY          0xEC
#define ATAPI_CMD_READ            0xA8
#define ATAPI_CMD_EJECT           0x1B

#define IDE_ATA        0x00
#define IDE_ATAPI      0x01

#define PCI_IDE_NATIVE(a) a & 1
#define PCI_IDE_CAN_SET_NATIVE(a) a & 2
#define PCI_IDE_SECONDARY_NATIVE(a) a & 4
#define PCI_IDE_SECONDARY_CAN_SET_NATIVE(a) a & 8
#define PCI_IDE_SUPPORT_DMA(a) (a & 0x80)
#define PCI_CLASS_IS_IDE(a) a == 0x0101;


typedef struct PRD{
    uint32_t address;
    uint16_t byte_count;
    uint16_t reserved;//set msb when last;
}__attribute__((packed)) PRD_T;

module_t module_data = {
    init,
    0xfae00000,
    "KIDM    ",
    0,
    0,
    0,
    fini
};

uint8_t native_ide_present = 0;

void fini();

enum DRIVE_TYPE{
    TYPE_NULL,
    TYPE_TMP,
    TYPE_IDE,
    TYPE_AHCI,
    TYPE_NVME,
    TYPE_USB,
    TYPE_FLOPPY, //Here, Navya, just for you
};


uint32_t volatile transferring_disk_index = -1;
uint32_t expected_ints = 0;
uint32_t recieved_ints = 0;
uint32_t volatile transferring_pid = 0;
uint8_t volatile primary_ata_locked = 0;

typedef struct drive_desc{
    uint32_t BARs[8];
    enum DRIVE_TYPE type;
    uint64_t size_sectors;
    uint32_t sector_size_bytes;
    struct{
        uint8_t irq_dispatched:1;
        uint8_t huge:1;//more than 2^28 sectors
        uint8_t locked:1;//semaphores!!!!!
        uint8_t slave:1;//is this drive a slave drive to another drive?
    }__attribute__((packed))flags;
    PRD_T *PRDT;
}drive_t;

drive_t drives[32] = {0};

//TODO: Make atomic for paralellism
void ata_acquire_primary_lock(){
    asm("cli");
    while(primary_ata_locked){
        asm("sti");
        asm("int $32");
        asm("cli\nmfence");
    }
    primary_ata_locked = 1;
    asm("sti");
}

//return 1 if ready, 0 if not
int ata_ready(uint32_t BAR, uint32_t BAR2, uint8_t drive){
    static uint16_t last_disk = 0;
    static uint16_t last_bar = 0;
    if(last_disk != drive && last_bar != BAR){
        last_disk = drive;
        last_bar = BAR;
        outb(BAR + ATA_DRIVE_HEAD, drive);
    }
    for(uint32_t i = 0; i < 4; i++){
        uint8_t _ = inb(BAR2 + ATA_STATUS);
    }
    uint8_t status = inb(BAR2 ATA_ALT_STATUS);
    // api(MODULE_API_PRINT, MODULE_NAME, "Status: %x", status);
    return (status >> 7) == 0 && !((status >> 3) & 1);
}

void ata_reset(uint16_t bar1){
    outw(bar1 ATA_DEVICE_CONTROL, 0x4);
    for(uint32_t i = 0; i < 4096; i++){
        asm volatile("" ::: "memory");
    }
    outw(bar1 ATA_DEVICE_CONTROL, 0x0);
}
//return index of first free drive descriptor
uint32_t find_free_drive(){
    for(uint32_t i = 0; i < 32; i++){
        if(drives[i].type == TYPE_NULL){
            return i;
        }
    }
    return -1;
}

inline void *align_page(void *ptr){
    return (void *)(((uintptr_t)ptr + PAGE_SIZE_BYTES - 1) & ~(PAGE_SIZE_BYTES - 1));
}

inline uint32_t max_u32(uint32_t a, uint32_t b){
    return a > b ? a : b;
}
inline uint32_t min_u32(uint32_t a, uint32_t b){
    return a < b ? a : b;
}

/*
 * Reads count bytes from an IDE/ATA disk starting at 64-bit byte offset.
 * Handles unaligned head and tail transfers safely using bounce buffers.
 * Returns the number of bytes read.
 */
int read_disk(vfile_t *file, void *ptr, uint64_t offset, uint64_t count){
    if(!file || !ptr){
        return 0;
    }
    // api(MODULE_API_PRINT, MODULE_NAME, "Read: %x %x\n", (uint32_t)offset, (uint32_t)count);
    const uint32_t LBA28_READ_BOUNDARY = 0x20000;
    const uint32_t LBA48_READ_BOUNDARY = 0x2000000;
    const uint32_t SECTOR_SZ = 0x200;
    uint64_t remaining_count = count;
    if(count == 0) return 0;
    if(offset & 0x1ff){
        uint64_t aligned_offset = offset & ~(uint64_t)0x1ff;
        uint32_t offset_in_sector = (uint32_t)(offset & 0x1ff);
        uint32_t max_head = SECTOR_SZ - offset_in_sector;
        uint32_t head = (count < max_head) ? (uint32_t)count : max_head;
        
        uint8_t *bounce = malloc(api, 1);
        if(!bounce){
            return 0;
        }
        // puts(api, MODULE_NAME, "Unaligned offset. Aligning\n");
        
        ata_read(file, bounce, aligned_offset, SECTOR_SZ);
        memcpy((char *)(bounce + offset_in_sector), (char *)ptr, head);
        free(api, bounce);
        if(count <= max_head){
            // puts(api, MODULE_NAME, "Returning early, no more to read!\n");
            return count;
        }
        remaining_count -= head;
        // offset += SECTOR_SZ - offset;
    }
    
    uint32_t max_read_size = drives[file->id].flags.huge ? LBA48_READ_BOUNDARY : LBA28_READ_BOUNDARY;
    // api(MODULE_API_PRINT, MODULE_NAME, "Reading from drive: %d\n", file->id);
    while(remaining_count > 0){
        size_t to_read = (remaining_count > max_read_size) ? max_read_size : (size_t)remaining_count;
        if(to_read & (PAGE_SIZE_BYTES - 1) && to_read > PAGE_SIZE_BYTES){
            api(MODULE_API_PRINT, MODULE_NAME, "Less than a page!\n");
            to_read -= (to_read & (PAGE_SIZE_BYTES - 1));
        }
        uint64_t done = count - remaining_count;
        if(to_read < PAGE_SIZE_BYTES){
            uint8_t *bounce = malloc(api, 1);
            if(!bounce){
                return (int)done;
            }
            ata_read(file, bounce, offset + done, PAGE_SIZE_BYTES);
            // api(MODULE_API_PRINT, MODULE_NAME, "count %x, total %x\n", count - remaining_count, to_read);
            for(uint32_t i = 0; i < to_read; i++){
                ((uint8_t *)ptr)[(uint32_t)done + i] = bounce[i];
            }
            free(api, bounce);
        }else{
            // api(MODULE_API_PRINT, MODULE_NAME, "ATA Reading (Pre)| File: %x, Ptr: %x, Offset: %x, Count: %x\n", file, ptr + (count - remaining_count), (uint32_t)(offset + count - remaining_count), to_read);
            ata_read(file, ((uint8_t *)ptr) + (uint32_t)done, offset + done, to_read);
            // puts(api, MODULE_NAME, "ATA Reading (Post)\n");
        }
        // api(MODULE_API_PRINT, MODULE_NAME, "To read %x, Remaining: %x\n", to_read, remaining_count);
        remaining_count -= to_read;
    }
    
    // api(MODULE_API_PRINT, MODULE_NAME, "End\n");
    
    return count;
}

/*
 * Writes count bytes to an IDE/ATA disk starting at 64-bit byte offset.
 * Handles unaligned head and tail transfers via read-modify-write bounce buffers.
 * Returns the number of bytes written.
 */
int write_disk(vfile_t *file, void *ptr, uint64_t offset, uint64_t count){
    if(!file || !ptr){
        return 0;
    }
    // api(MODULE_API_PRINT, MODULE_NAME, "Read: %x %x\n", (uint32_t)offset, (uint32_t)count);
    const uint32_t LBA28_WRITE_BOUNDARY = 0x20000;
    const uint32_t LBA48_WRITE_BOUNDARY = 0x2000000;
    const uint32_t SECTOR_SZ = 0x200;
    uint64_t remaining_count = count;
    if(count == 0) return 0;
    if(offset & 0x1ff){
        uint64_t aligned_offset = offset & ~(uint64_t)0x1ff;
        uint32_t offset_in_sector = (uint32_t)(offset & 0x1ff);
        uint32_t max_head = SECTOR_SZ - offset_in_sector;
        uint32_t head = (count < max_head) ? (uint32_t)count : max_head;
        
        uint8_t *bounce = malloc(api, 1);
        if(!bounce){
            return 0;
        }
        // puts(api, MODULE_NAME, "Unaligned offset. Aligning\n");
        
        ata_read(file, bounce, aligned_offset, SECTOR_SZ);
        memcpy((char *)ptr, (char *)(bounce + offset_in_sector), head);
        ata_write(file, bounce, aligned_offset, SECTOR_SZ);
        free(api, bounce);
        if(count <= max_head){
            // puts(api, MODULE_NAME, "Returning early, no more to read!\n");
            return count;
        }
        remaining_count -= head;
        // offset += SECTOR_SZ - offset;
    }
    
    uint32_t max_read_size = drives[file->id].flags.huge ? LBA48_WRITE_BOUNDARY : LBA28_WRITE_BOUNDARY;
    // api(MODULE_API_PRINT, MODULE_NAME, "Reading from drive: %d\n", file->id);
    while(remaining_count > 0){
        size_t to_write = (remaining_count > max_read_size) ? max_read_size : (size_t)remaining_count;
        if(to_write & (PAGE_SIZE_BYTES - 1) && to_write > PAGE_SIZE_BYTES){
            api(MODULE_API_PRINT, MODULE_NAME, "Less than a page!\n");
            to_write -= (to_write & (PAGE_SIZE_BYTES - 1));
        }
        uint64_t done = count - remaining_count;
        if(to_write < PAGE_SIZE_BYTES){
            uint8_t *bounce = malloc(api, 1);
            if(!bounce){
                return (int)done;
            }
            ata_read(file, bounce, offset + done, PAGE_SIZE_BYTES);
            // api(MODULE_API_PRINT, MODULE_NAME, "count %x, total %x\n", count - remaining_count, to_read);
            for(uint32_t i = 0; i < to_write; i++){
                ((uint8_t *)bounce)[i] = ((uint8_t*)ptr)[(uint32_t)done + i];
            }
            ata_write(file, bounce, offset + done, PAGE_SIZE_BYTES);
            free(api, bounce);
        }else{
            // api(MODULE_API_PRINT, MODULE_NAME, "ATA Reading (Pre)| File: %x, Ptr: %x, Offset: %x, Count: %x\n", file, ptr + (count - remaining_count), (uint32_t)(offset + count - remaining_count), to_read);
            ata_write(file, ((uint8_t *)ptr) + (uint32_t)done, offset + done, to_write);
            // puts(api, MODULE_NAME, "ATA Reading (Post)\n");
        }
        // api(MODULE_API_PRINT, MODULE_NAME, "To read %x, Remaining: %x\n", to_read, remaining_count);
        remaining_count -= to_write;
    }
    
    // api(MODULE_API_PRINT, MODULE_NAME, "End\n");
    
    return count;
}

int ata_write(vfile_t *file, void *ptr, uint64_t offset, uint64_t count){
    if (count == 0) return -1;
    drive_t drive = drives[file->id];
    uint16_t io_base = drive.BARs[0] &0xfffe;
    uint16_t ctrl_base = drive.BARs[1] &0xfffe;
    uint16_t bm_base = drive.BARs[4] & ~3;
    // puts(api, MODULE_NAME, "Prelock\n");
    ata_acquire_primary_lock();
    // puts(api, MODULE_NAME, "Postlock\n");
    
    PRD_T *prdt = drive.PRDT;
    // api(MODULE_API_PRINT, MODULE_NAME, "%x, %x, %x, %x\n", io_base, ctrl_base, bm_base, api(MODULE_API_PADDR, prdt));
    uint32_t pages = (count + 4095) / 4096;
    
    // api(MODULE_API_PRINT, MODULE_NAME, "pid: %x, index: %x\n", transferring_pid, transferring_disk_index);
    // while(transferring_disk_index != -1);
    uint32_t sector_count = pages*8;
    // api(MODULE_API_PRINT, MODULE_NAME, "pages: %x, scount: %x\n", pages, sector_count);
    if (sector_count == 0) return -1;
        
    uint32_t prdt_count = 0;
    uint32_t boundary_page = 0;
    for (uint32_t i = 0; i < pages;) {
        //adjust for consecutive pages
        uint32_t paddr_offset = (uintptr_t)ptr & 0xfff;
        uintptr_t paddr = api(MODULE_API_PADDR, ptr + (i << 12));
        uint32_t ccount = 0;
        while((i + ccount) < pages && api(MODULE_API_PADDR, ptr + ((i + ccount) << 12)) == paddr + (ccount * PAGE_SIZE_BYTES) && ccount < 16){
            uintptr_t next_paddr = api(MODULE_API_PADDR, ptr + ((i + ccount + 1) << 12)) + paddr_offset;
            ccount++;
            if((next_paddr & 0xffff) + PAGE_SIZE_BYTES >= 0x10000){
                // puts(api, MODULE_NAME, "Crosses 64k boundary!\n");
                boundary_page = ccount;
            }
            // api(MODULE_API_PRINT, MODULE_NAME, "Addr: %x\n", paddr + ((ccount + i) << 12));
        }
        
        
        prdt[prdt_count].address = api(MODULE_API_PADDR, ptr + (i << 12)) + paddr_offset;
        // api(MODULE_API_PRINT, MODULE_NAME, "Accrued consecutives: %x | Starting at: %x\n", ccount, prdt[prdt_count].address);
        uintptr_t new_paddr = api(MODULE_API_PADDR, ptr + ((i + ccount - 1) << 12));
        if(((new_paddr + paddr_offset)& 0xffff) + PAGE_SIZE_BYTES >= 0x10000 || boundary_page){
            uint32_t prd_offset = (paddr & 0xffff) + paddr_offset;
            uint32_t bytes_to_boundary = 0x10000 - prd_offset;
            uint32_t second_count = (ccount * PAGE_SIZE_BYTES) - bytes_to_boundary;
            // api(MODULE_API_PRINT, MODULE_NAME, "Bytes to boundary: %x | prd_offset: %x | Second count: %x | Total: %x\n", bytes_to_boundary, prd_offset, second_count, ccount * PAGE_SIZE_BYTES);
            prdt[prdt_count].byte_count = bytes_to_boundary;
            prdt[prdt_count].reserved = 0;
            prdt_count++;
            prdt[prdt_count].address = paddr + paddr_offset + bytes_to_boundary; 
            prdt[prdt_count].byte_count = second_count;
            // api(MODULE_API_PRINT, MODULE_NAME, "Entry 2:Starting at: %x | Count: %x\n", prdt[prdt_count].address, prdt[prdt_count].byte_count);
        }
        else{
            prdt[prdt_count].byte_count = PAGE_SIZE_BYTES * ccount;
        }
        // api(MODULE_API_PRINT, MODULE_NAME, "ADDR: %x, Count: %x", ptr + (i << 12), api(MODULE_API_PADDR, prdt));
        prdt[prdt_count].reserved = 0;
        i += (ccount);
        if(i >= pages - 1){
            prdt[prdt_count].reserved = 0x8000;
            // api(MODULE_API_PRINT, MODULE_NAME, "Reserved: %x\n", prdt[i].reserved);
        }
        prdt_count++;
    }
    outb(ctrl_base, 0x00);
    outb(bm_base + 2, 0x06);
    outl(bm_base + 4, api(MODULE_API_PADDR, prdt));
    uint32_t test = inl(bm_base + 4);
    // api(MODULE_API_PRINT, MODULE_NAME, "PRDT (Read back from busmaster): %x\n", test);
    outb(bm_base, 0x08);
    
    while(!ata_ready(io_base, ctrl_base, drive.flags.slave << 4)){
        asm("int $32\n");
    }
    uint64_t lba = offset >> 9;
    // uint64_t lba = 0;
    outb(io_base + ATA_DRIVE_HEAD, 0x40 | (drive.flags.slave << 4) | ((lba >> 24) & 0x0F));
    
    if (drive.flags.huge) {
        // 48-bit LBA (use READ_DMA_EXT)
        outb(io_base + ATA_SECTOR_COUNT, sector_count >> 8);
        outb(io_base + ATA_LBA_LOW,     (lba >> 24) & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 32) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 40) & 0xFF);
        outb(io_base + ATA_SECTOR_COUNT, sector_count & 0xFF);
        outb(io_base + ATA_LBA_LOW,     lba & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 8) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 16) & 0xFF);
        uint32_t volatile status = inb(io_base + ATA_STATUS);
        while(status & 0x80 || !(status & 0x40)) status = inb(io_base + ATA_STATUS);
        outb(io_base + ATA_COMMAND, ATA_CMD_WRITE_DMA_EXT);
    } else {
        // 28-bit LBA (use READ_DMA)
        outb(io_base + ATA_SECTOR_COUNT, sector_count);
        outb(io_base + ATA_LBA_LOW,     lba & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 8) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 16) & 0xFF);
        uint32_t volatile status = inb(io_base + ATA_STATUS);
        while(status & 0x80 || !(status & 0x40)) status = inb(io_base + ATA_STATUS);
        outb(io_base + ATA_COMMAND, ATA_CMD_WRITE_DMA);
    }
    expected_ints = pages;
    recieved_ints = 0;
    
    asm("cli");
    // puts(api, MODULE_NAME, "cli\n");
    transferring_disk_index = file->id;
    uint32_t cpid = api(MODULE_API_GET_CPID);
    
    api(MODULE_API_BLOCK_PID, cpid);
    transferring_pid = cpid;
    
    outb(bm_base, 0x01); 
    // asm("sti"); // TODO: Make it so that instead of sti(), restore interrupt flag
    if(!api(MODULE_API_IS_INTERRUPT)) asm("sti");
    
    uint8_t status = inb(ctrl_base);
    uint8_t bm_status = inb(bm_base + 2);
    // api(MODULE_API_PRINT, MODULE_NAME, "Status: (ATA)%x, (Busmaster)%x\n", status, bm_status);
    // if(ATA_ABRT(status)){
        //     puts(api, MODULE_NAME, "Command aborted\n");
        //     return -1;
        // }
    asm("int $32\n");
    
    return 0;
}

uint32_t int_tsc = 0;

int ata_read(vfile_t *file, uint8_t *ptr, uint64_t offset, uint64_t count) {
    if (count == 0) return -1;
    
    uint32_t start_tsc = __rdtsc();
    
    drive_t drive = drives[file->id];
    uint16_t io_base = drive.BARs[0] &0xfffe;
    uint16_t ctrl_base = drive.BARs[1] &0xfffe;
    uint16_t bm_base = drive.BARs[4] & ~3;
    
    ata_acquire_primary_lock();
    
    PRD_T *prdt = drive.PRDT;
    // api(MODULE_API_PRINT, MODULE_NAME, "%x, %x, %x, %x\n", io_base, ctrl_base, bm_base, api(MODULE_API_PADDR, prdt));
    uint32_t pages = (count + 4095) / 4096;
    
    // api(MODULE_API_PRINT, MODULE_NAME, "pid: %x, index: %x\n", transferring_pid, transferring_disk_index);
    // while(transferring_disk_index != -1);
    uint32_t sector_count = pages*8;
    // api(MODULE_API_PRINT, MODULE_NAME, "pages: %x, scount: %x\n", pages, sector_count);
    if (sector_count == 0) return -1;
    
    uint32_t prdt_count = 0;
    uint32_t boundary_page = 0;
    for (uint32_t i = 0; i < pages;) {
        //adjust for consecutive pages
        uint32_t paddr_offset = (uintptr_t)ptr & 0xfff;
        uintptr_t paddr = api(MODULE_API_PADDR, ptr + (i << 12));
        uint32_t ccount = 0;
        while((i + ccount) < pages && api(MODULE_API_PADDR, ptr + ((i + ccount) << 12)) == paddr + (ccount * PAGE_SIZE_BYTES) && ccount < 16){
            uintptr_t next_paddr = api(MODULE_API_PADDR, ptr + ((i + ccount + 1) << 12)) + paddr_offset;
            ccount++;
            if((next_paddr & 0xffff) + PAGE_SIZE_BYTES >= 0x10000){
                // puts(api, MODULE_NAME, "Crosses 64k boundary!\n");
                boundary_page = ccount;
            }
            // api(MODULE_API_PRINT, MODULE_NAME, "Addr: %x\n", paddr + ((ccount + i) << 12));
        }
        
        
        prdt[prdt_count].address = api(MODULE_API_PADDR, ptr + (i << 12)) + paddr_offset;
        // api(MODULE_API_PRINT, MODULE_NAME, "Accrued consecutives: %x | Starting at: %x\n", ccount, prdt[prdt_count].address);
        uintptr_t new_paddr = api(MODULE_API_PADDR, ptr + ((i + ccount - 1) << 12));
        if(((new_paddr + paddr_offset)& 0xffff) + PAGE_SIZE_BYTES >= 0x10000 || boundary_page){
            uint32_t prd_offset = (paddr & 0xffff) + paddr_offset;
            uint32_t bytes_to_boundary = 0x10000 - prd_offset;
            uint32_t second_count = (ccount * PAGE_SIZE_BYTES) - bytes_to_boundary;
            // api(MODULE_API_PRINT, MODULE_NAME, "Bytes to boundary: %x | prd_offset: %x | Second count: %x | Total: %x\n", bytes_to_boundary, prd_offset, second_count, ccount * PAGE_SIZE_BYTES);
            prdt[prdt_count].byte_count = bytes_to_boundary;
            prdt[prdt_count].reserved = 0;
            prdt_count++;
            prdt[prdt_count].address = paddr + paddr_offset + bytes_to_boundary; 
            prdt[prdt_count].byte_count = second_count;
            // api(MODULE_API_PRINT, MODULE_NAME, "Entry 2:Starting at: %x | Count: %x\n", prdt[prdt_count].address, prdt[prdt_count].byte_count);
        }
        else{
            prdt[prdt_count].byte_count = PAGE_SIZE_BYTES * ccount;
        }
        // api(MODULE_API_PRINT, MODULE_NAME, "ADDR: %x, Count: %x", ptr + (i << 12), api(MODULE_API_PADDR, prdt));
        prdt[prdt_count].reserved = 0;
        i += (ccount);
        if(i >= pages - 1){
            prdt[prdt_count].reserved = 0x8000;
            // api(MODULE_API_PRINT, MODULE_NAME, "Reserved: %x\n", prdt[i].reserved);
        }
        prdt_count++;
    }
    outb(ctrl_base, 0x00);
    outb(bm_base + 2, 0x06);
    outl(bm_base + 4, api(MODULE_API_PADDR, prdt));
    uint32_t test = inl(bm_base + 4);
    // api(MODULE_API_PRINT, MODULE_NAME, "PRDT (Read back from busmaster): %x\n", test);
    outb(bm_base, 0x08);
    
    while(!ata_ready(io_base, ctrl_base, drive.flags.slave << 4)){
        asm("int $32\n");
    }
    uint64_t lba = offset >> 9;
    // uint64_t lba = 0;
    outb(io_base + ATA_DRIVE_HEAD, 0x40 | (drive.flags.slave << 4) | ((lba >> 24) & 0x0F));
    
    if (drive.flags.huge) {
        // 48-bit LBA (use READ_DMA_EXT)
        outb(io_base + ATA_SECTOR_COUNT, sector_count >> 8);
        outb(io_base + ATA_LBA_LOW,     (lba >> 24) & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 32) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 40) & 0xFF);
        outb(io_base + ATA_SECTOR_COUNT, sector_count & 0xFF);
        outb(io_base + ATA_LBA_LOW,     lba & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 8) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 16) & 0xFF);
        uint32_t volatile status = inb(io_base + ATA_STATUS);
        while(status & 0x80 || !(status & 0x40)) status = inb(io_base + ATA_STATUS);
        outb(io_base + ATA_COMMAND, ATA_CMD_READ_DMA_EXT);
    } else {
        // 28-bit LBA (use READ_DMA)
        outb(io_base + ATA_SECTOR_COUNT, sector_count);
        outb(io_base + ATA_LBA_LOW,     lba & 0xFF);
        outb(io_base + ATA_LBA_MID,     (lba >> 8) & 0xFF);
        outb(io_base + ATA_LBA_HIH,    (lba >> 16) & 0xFF);
        uint32_t volatile status = inb(io_base + ATA_STATUS);
        while(status & 0x80 || !(status & 0x40)) status = inb(io_base + ATA_STATUS);
        outb(io_base + ATA_COMMAND, ATA_CMD_READ_DMA);
    }
    expected_ints = pages;
    recieved_ints = 0;
    
    asm("cli");
    transferring_disk_index = file->id;
    uint32_t cpid = api(MODULE_API_GET_CPID);
    // api(MODULE_API_PRINT, MODULE_NAME, "Cpid: %x", cpid);
    api(MODULE_API_BLOCK_PID, cpid);
    transferring_pid = cpid;
    
    outb(bm_base, 0x09); 
    // asm("sti"); // TODO: Make it so that instead of sti(), restore interrupt flag
    if(!api(MODULE_API_IS_INTERRUPT)) asm("sti");
    
    uint8_t status = inb(ctrl_base);
    uint8_t bm_status = inb(bm_base + 2);
    // api(MODULE_API_PRINT, MODULE_NAME, "Status: (ATA)%x, (Busmaster)%x\n", status, bm_status);
    // if(ATA_ABRT(status)){
    //     puts(api, MODULE_NAME, "Command aborted\n");
    //     return -1;
    // }
    uint32_t mid_tsc = __rdtsc();
    asm("int $32\n");
    uint32_t end_tsc = __rdtsc();
    
    // api(MODULE_API_PRINT, MODULE_NAME, "%x, %x, %x, %x\n", start_tsc, mid_tsc, int_tsc, end_tsc);
    
    return 0;
}
uint32_t int_count = 0;
cpu_registers_t *int_handler(cpu_registers_t * regs){
    if(transferring_disk_index == -1){
        return regs;
    }
    
    drive_t drive = drives[transferring_disk_index];
    uint16_t dmabar = drive.BARs[4] & ~3;
    uint16_t io_base = drive.BARs[0] & 0xfffe;
    
    uint8_t status = inb(dmabar + 2);
    
    // api(MODULE_API_PRINT, MODULE_NAME, "Interrupt called, %x\n", status);
    
    if(!(status & 0x4)){
        return regs;
    }
    
    if(status & 0x1){
        //seems to be causing issues (I suspect with the PRDT.)
        //Removing this seems to work. Tested on a total read size of 0x10000 (64 KiB)
        //IF there is any weird drive behavior, check here.
        //
        //Fair warning, once I have a SATA and or NVME driver, i will probably stop maintaining this unless it is *critical* to users.
        //Fortunately, however, I am the only user.
        // return regs;
    }
    
    //stop dma
    outb(dmabar, 0x0);
    
    uint8_t ata_status = inb(io_base + ATA_STATUS);
    
    outb(dmabar + 2, status & 0x6);
    
    if(status & 0x2){
        api(MODULE_API_PRINT, MODULE_NAME, "DMA Error, BM: %x ATA: %x\n", status, ata_status);
        
        transferring_disk_index = -1;
        api(MODULE_API_UNBLOCK_PID, transferring_pid);
        transferring_pid = 0;
        primary_ata_locked = 0;
        
        return regs;
    }
    outb(0x70, 0x80);
    uint8_t end_s = inb(0x71);
    outb(0x70, 0x82);
    uint8_t end_m = inb(0x71);
    int_count++;
    transferring_disk_index = -1;
    api(MODULE_API_UNBLOCK_PID, transferring_pid);
    transferring_pid = 0;
    primary_ata_locked = 0;
    int_tsc = __rdtsc();
    return regs;
}



//dma set 0x80 for udma
//
void ata_set_dma(uint32_t index, uint8_t dma_mode){
    uint16_t bar0 = drives[index].BARs[0] &0xfffe;
    uint16_t bar1 = drives[index].BARs[1] &0xfffe;
    
    while(!ata_ready(bar0, bar1, drives[index].flags.slave << 4));
    
    outb(bar0 + ATA_FEATURES, 0x3);
    uint8_t dma_set = ((dma_mode & 0x80) ? (1 << 6) : (1 << 5)) | dma_mode & 0x7f;
    outb(bar0 + ATA_SECTOR_COUNT, dma_set);
    outb(bar0 + ATA_LBA_LOW, 0);
    outb(bar0 + ATA_LBA_MID, 0);
    outb(bar0 + ATA_LBA_HIH, 0);
    outb(bar0 + ATA_COMMAND, 0xEF);
    
    while (ATA_BSY(inb(bar0 + ATA_STATUS)));
    uint8_t status = inb(bar0 + ATA_STATUS);
    if (ATA_ERR(status)) {
        api(MODULE_API_PRINT, MODULE_NAME, "Failed to enable DMA mode\n");
    }
}

//return 255 if err/ does not exist
//return 0 if is ATA drive
//return 1 if is ATAPI
//return 2 if is SATA
//return 3 if is SATAPI
uint8_t ata_identify(uint32_t index, uint16_t disk){
    uint16_t bar0 = drives[index].BARs[0] &0xfffe;
    uint16_t bar1 = drives[index].BARs[1] &0xfffe;
    if(!ata_ready(bar0, bar1, disk & 0x10)){
        return -1;
    }
    // outb(bar0 ATA_DRIVE_HEAD, disk);
    outb(bar0 + ATA_SECTOR_COUNT, 0);
    outb(bar0 + ATA_LBA_LOW, 0);
    outb(bar0 + ATA_LBA_MID, 0);
    outb(bar0 + ATA_LBA_HIH, 0);
    outb(bar0 + ATA_COMMAND, ATA_CMD_IDENTIFY);
    
    uint8_t status = inb(bar0 + ATA_STATUS);
    if (status == 0x00) return -1; // No device

    while (ATA_BSY(status)) {
        status = inb(bar0 + ATA_STATUS);
        if (ATA_ERR(status)) return -1;
    }

    // Check device signature for non-ATA devices
    uint8_t lba_mid  = inb(bar0 + ATA_LBA_MID);
    uint8_t lba_high = inb(bar0 + ATA_LBA_HIH);
    if (lba_mid != 0 || lba_high != 0) {
        return -1; // Not an ATA device or no device
    }

    // Check for DRQ
    status = inb(bar0 + ATA_STATUS);
    if (!(ATA_DRQ(status))) return -1;
    
    uint16_t identify[256] = {0};
    for(uint16_t i = 0; i < 256; i++){
        identify[i] = inw(bar0 + ATA_DATA);
    }
    // drives[index].size_sectors
    uint32_t lba48 = (identify[83] & (1 << 10));
    drives[index].flags.huge = lba48 ? 1 : 0;
    drives[index].size_sectors = !lba48 ? (identify[60] | (identify[61] << 16)) : ((uint64_t)(identify[100]) | (uint64_t)(identify[101] << 16) | ((uint64_t)identify[102] << 32));
    api(MODULE_API_PRINT, MODULE_NAME, "Sector Count: %x\n", drives[index].size_sectors);
    if (!(identify[49] & (1 << 8))) {
        api(MODULE_API_PRINT, MODULE_NAME, "Drive does not support DMA\n");
        return -1;
    }
    uint16_t udma_mode = identify[88] & 0xff;
    uint16_t mdma_mode = identify[63] & 0xff;
    // api(MODULE_API_PRINT, MODULE_NAME, "DMA Modes\nUDMA: %x\nMDMA: %x\n", udma_mode, mdma_mode);
    int highest = 0;
    uint8_t dma = udma_mode != 0 ? udma_mode : mdma_mode;
    while(dma){
        highest++;
        dma >>= 1;
    }
    ata_set_dma(index, (udma_mode ? 0x80 : 0) | highest);
    char fname[32];
    strcpy("/dev/disk/ide", fname);
    uint8_t ata_drives = 0;
    for(uint32_t i  = 0; i < 32; i++){
        if(drives[i].type == TYPE_IDE) ata_drives++;
    }
    drives[index].type = TYPE_IDE;
    uint32_t prdt_phys = api(MODULE_API_PMALLOC64K);
    drives[index].PRDT = (void *)api(MODULE_API_KMALLOC_PADDR, prdt_phys, 16);
    itoa(ata_drives, fname + strlen(fname), 10);
    vfile_t *new_file = fcreate(api, fname, FS_FILE_SYSTEM);
    api(MODULE_API_PRINT, MODULE_NAME, "New File: %x, Name: %s\n", new_file, new_file->name);
    //
    //
    //
    //  RIGHT HERE
    //
    //
    //
    // new_file->read = ata_read;
    // new_file->write = ata_write;
    new_file->id = index;
    new_file->fileops = &ide_fileops;
    new_file->block_size_bytes = 512;
    new_file->size = drives[index].size_sectors * 512ULL;
    puts(api, "KIDM", "Valid Drive!\n");
    api(MODULE_API_DISPATCH_MESSAGE, (uint32_t)MESSAGE_DEVICE_ADD, new_file);
    return 0;
}

void ide_init(uint32_t BARS[5]){
    uint32_t primary_index = find_free_drive();
    if(primary_index == -1){
        return;
    }
    drives[primary_index].type = TYPE_TMP;
    uint32_t primary_slave_index = find_free_drive();
    if(primary_slave_index != -1){
        drives[primary_slave_index].type = TYPE_TMP;
    }
    // uint32_t secondary_index = find_free_drive();
    // if(secondary_index != -1){
    //     drives[secondary_index].type = TYPE_TMP;
    // }
    // uint32_t secondary_slave_index = find_free_drive();
    // if(secondary_slave_index != -1){
    //     drives[secondary_slave_index].type = TYPE_TMP;
    // }
    for(int i = 0; i < 2; i++){
        drives[primary_index].BARs[i] = BARS[i];
        drives[primary_slave_index].BARs[i] = BARS[i];
        // drives[secondary_index].BARs[i] = BARS[i+2];
        // drives[secondary_slave_index].BARs[i] = BARS[i+2];
    }
    drives[primary_index].BARs[4] = BARS[4];
    drives[primary_slave_index].BARs[4] = BARS[4];
    drives[primary_slave_index].flags.slave = 1;
    // drives[secondary_index].BARs[4] = BARS[4];
    // drives[secondary_slave_index].BARs[4] = BARS[4];
    // drives[secondary_slave_index].flags.slave = 1;
    //now call ATA IDENTIFY
    uint8_t master_status = ata_identify(primary_index, ATA_MASTER);
    uint8_t slave_status = ata_identify(primary_slave_index, ATA_SLAVE);
    if(master_status == -1){
        drives[primary_index].type = TYPE_NULL;
    }
    if(slave_status == -1){
        drives[primary_slave_index].type = TYPE_NULL;
    }
    // master_status = ata_identify(secondary_index, ATA_MASTER);
    // slave_status = ata_identify(secondary_slave_index, ATA_SLAVE);
    // if(master_status == -1){
    //     drives[secondary_index].type = TYPE_NULL;
    // }
    // if(slave_status == -1){
    //     drives[secondary_slave_index].type = TYPE_NULL;
    // }
    // outb(BARS[4] >> 1, 0x0);
    // int volatile tt = 0;
    // while(tt < 50000){
    //     tt++;
    // }
    
}

/*
 * Populates out with metadata for an IDE disk device file, reporting total
 * drive size in bytes based on IDENTIFY sector count.
 * Returns 0 on success, -1 on invalid arguments.
 */
static int disk_stat(vfile_t *file, dirent_t *out){
    if(!file || !out || file->id >= 32){
        return -1;
    }
    memclr((char *)out, sizeof(dirent_t));
    uint32_t name_len = strlen(file->name);
    if(name_len >= sizeof(out->name)){
        name_len = sizeof(out->name) - 1;
    }
    memcpy(file->name, out->name, name_len);
    out->name[name_len] = 0;
    out->size = drives[file->id].size_sectors * (file->block_size_bytes ? (uint64_t)file->block_size_bytes : 512ULL);
    out->flags = file->flags;
    out->permissions = file->permissions;
    out->owner_uid = file->owner_uid;
    out->owner_gid = file->owner_gid;
    return 0;
}

void init(KOS_MAPI_FP module_api, uint32_t api_version){
    api = module_api;
    api(MODULE_API_PRINT, MODULE_NAME, "KIDM Storage Driver Module v0.1.0\nSupported interfaces: \n- PATA\n");
    
    int status = api(MODULE_API_REGISTER, &module_data);
    if(status){
        api(MODULE_API_PRINT, MODULE_NAME, "Failed to register module, exiting\n");
        return;
    }
    api(MODULE_API_PRINT, MODULE_NAME, "Assigned Key: %x\n", module_data.key);
    api(MODULE_API_ADDINT, 15, module_data.key, int_handler);
    api(MODULE_API_ADDINT, 14, module_data.key, int_handler);
    
    //must be initialized here, cause the pointer will be assigned at compile time if not
    ide_fileops = (fileops_t){
        0,
        0,
        write_disk,
        read_disk,
        0,
        0,
        0,
        disk_stat,
    };
    
    // api(MODULE_API_ADDINT, 0, module_data.key, int_handler);
    vfile_t *pci_drive_dir = fopen(api, "/dev/pci/disk");
    if(!pci_drive_dir){
        puts(api, MODULE_NAME, "Failed to open /dev/pci/disk\n");
        return;
    }
    // vfile_t **dir_data = (pci_drive_dir->ptr);
    
    const uint32_t PCI_SEARCH_COUNT = 64;
    
    vfile_t *dir_data = malloc(api, (PCI_SEARCH_COUNT * sizeof(vfile_t) + 4095)/4096);
    
    uint32_t file_count = api(MODULE_API_READ, pci_drive_dir, dir_data, (uint64_t)0, (uint64_t)(PCI_SEARCH_COUNT * sizeof(vfile_t)))/sizeof(vfile_t);
    api(MODULE_API_PRINT, MODULE_NAME, "File count: %x\n", file_count);
    
    for(uint32_t i = 0; i < file_count; i++){
        vfile_t *current_file = &(dir_data[i]);
        uint32_t class = 0;
        fread(api, current_file, &class, 0x8, sizeof(uint32_t));
        uint32_t progif = class >> 8 & 0xff;
        class >>= 16;
        api(MODULE_API_PRINT, MODULE_NAME, "Class: %x, %x\n", class, progif);
        if(class == 0x101 && PCI_IDE_SUPPORT_DMA(progif) && !native_ide_present){ //in this house, we only support DMA.
            uint32_t BARs[5] = {0};
            fread(api, current_file, BARs, 0x10, 5*sizeof(uint32_t));
            if(PCI_IDE_NATIVE(~progif)){
                native_ide_present = 1;
                BARs[0] = (ATA_PRIMARY_BUS) | 1;
                BARs[1] = (ATA_PRIMARY_BUS + 0x206) | 1;
            }
            // if(PCI_IDE_SECONDARY_NATIVE(~progif)){
            //     BARs[2] = (ATA_SECONDARY_BUS) | 1;
            //     BARs[3] = (ATA_SECONDARY_BUS + 0x206) | 1;
            // }
            ide_init(BARs);
        }
    }
    return;
}


void fini(){
    //destroy all objects, free memory, and exit
    return; //nothing to do (yet)
}