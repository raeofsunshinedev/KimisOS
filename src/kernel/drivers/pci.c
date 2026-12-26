#include "pci.h"
#include "../shared/kstdlib.h"
#include "cpuio.h"
#include "../system/vfs.h"
#include "../shared/string.h"
#include "../shared/memory.h"
#include "../drivers/serial.h"
#define MODULE_NAME "PCI"

char *classes[][20] = {
    {},
    {"scsi", "ide", "floppy", "ipi", "raid", "ata", "sata", "sascsi", "nvm"},
    {"eth", "tring", "fddi", "atm", "isdn", "wordfip", "picmg", "infband", "fabric"},
    {"vga", "xga", "nvga3d"},
    {},
    {},
    {"host", "isa", "eisa", "mca", "pci", "pcmcia", "nubus", "cardbus"},
    {},
    {"pic", "dma", "timer", "rtc"}
    
};

uint16_t pci_read_config(uint32_t bus, uint32_t slot, uint32_t func, uint8_t offset){
    uint32_t address = (uint32_t)(((bus & 0xff) << 16) | ((slot & 0x1f) << 11) | ((func & 7) << 8) | (offset & 0xfc) | ((uint32_t)0x80000000));
    outl(0xcf8, address);
    uint16_t tmp = (uint16_t)((inl(0xcfc) >> ((offset & 3) * 8)) & 0xffff);
    return tmp;
}
uint16_t pci_write_config(uint32_t bus, uint32_t slot, uint32_t func, uint8_t offset, uint16_t word){
    uint32_t address = (uint32_t)(((bus & 0xff) << 16) | ((slot & 0x1f) << 11) | ((func & 7) << 8) | (offset & 0xfc) | ((uint32_t)0x80000000));
    outl(0xcf8, address);
    outw(0xcfc + (offset & 0x2), word);
    return 0;
}

int pci_read_file(vfile_t *file, uint32_t *buffer, uint64_t offset, uint64_t count){
    uint8_t bus = file->id >> 16;
    uint8_t func = file->id>> 8 & 0xff;
    uint8_t slot = file->id & 0xff;
    
    if(!file || !buffer){
        return 0;
    }
    
    if(offset + count > 0xff){
        count = 0xff - offset;
    }
    
    for(uint32_t i = 0; i < (count)/sizeof(uint32_t); i++){
        buffer[i] = (uint32_t)pci_read_config(bus, slot, func, offset + i*4) | (pci_read_config(bus, slot, func, (uint8_t)offset + i*4 + 2) << 16);
    }
    return count;
}
int pci_write_file(vfile_t *file, uint32_t *buffer, uint64_t offset, uint64_t count){
    uint8_t bus = file->id >> 16;
    uint8_t func = file->id>> 8 & 0xff;
    uint8_t slot = file->id & 0xff;
    
    if(!file || !buffer){
        return 0;
    }
    
    if(offset + count > 0xff){
        count = 0xff - offset;
    }
    
    for(uint32_t i = 0; i < (count)/sizeof(uint32_t); i++){
        // buffer[i] = (uint32_t)pci_read_config(bus, slot, func, offset + i*4) | (pci_read_config(bus, slot, func, (uint8_t)offset + i*4 + 2) << 16);
        pci_write_config(bus, slot, func, offset + i * 4, buffer[i] & 0xffff);
        pci_write_config(bus, slot, func, offset + i * 4 + 2, buffer[i] >> 16);
    }
    return count;
}

fileops_t pci_fileops = {
    0,
    0,
    pci_write_file,
    pci_read_file,
};

void pci_make_file(uint32_t class, uint8_t bus, uint8_t slot, uint8_t func){
    char str[256] = "/dev/pci/\0";
    char *dev = classes[(class >> 8) & 0xff][class & 0xff];
    switch(class >> 8){
        case 0x1://PCI class 0x1 is disks
        // printf("!!STR: %s, LEN: %d!!", str, strlen(str));
        strcpy("disk/", str + strlen(str));
        uint32_t l = (uint32_t)pci_read_config(bus, slot, func, 0x4) | (uint32_t)pci_read_config(bus, slot, func, 0x6) << 16;
        pci_write_config(bus, slot, func, 0x4, l | 4);
        break;
        case 0x2://PCI class 0x2 is network controllers
        strcpy("net/", str + strlen(str));
        break;
        case 0x3://PCI class 0x3 is video controllers
        strcpy("video/", str + strlen(str));
        break;
        case 0x6://PCI class 0x6 is bridge controllers
        strcpy("bridge/", str + strlen(str));
        break;
    }
    strcpy(dev,str+strlen(str));
    // vfile_t *file = fcreate(str, VFILE_DEVICE, pci_write_file, pci_read_file);
    char num[10];
    char cpy[256];
    vfile_t *file = 0;
    uint8_t tries = 0;
    // while(file == 0){
        itoa(tries++, num, 10);
        strcpy(str, cpy);
        strcpy(num, cpy + strlen(cpy));
        file = fcreate(cpy, 0);
        // file->read = pci_read_file;
        // file->write = pci_write_file;
        // if(file == 0) break;
        if(!file){
            mlog(MODULE_NAME, "Failed to make file for PCI device %s!\n", MLOG_PRINT, cpy);
            return;
        }
        mlog(MODULE_NAME, "PCI file: %s\n", MLOG_PRINT, cpy);
        // printf("ASSERT file == null: %d\n", file == 0);
        file->fileops = &pci_fileops;
    // }
    file->size = 0xff;
    file->id = (uint32_t)slot | ((uint32_t)func << 8) | ((uint32_t)bus << 16);
}

void pci_read_funcs(uint8_t bus, uint8_t slot){
    for(uint16_t i = 1; i < 8; i++){
        //read each function of device
        uint32_t vendor = pci_read_config(bus, slot, i, 0);
        if(vendor != 0xffff){
            uint16_t device = pci_read_config(bus, slot, i, 2);
            uint16_t header = pci_read_config(bus, slot, i, 0xe);
            uint16_t class = pci_read_config(bus, slot, i, 0xa);
            mlog(MODULE_NAME, "Device found! Func: %d, Vendor: %x, Device: %x, Class: %x, Header: %x\n", MLOG_PRINT, i, vendor, device, class, header);
            pci_make_file(class, bus, slot, i);
        }
        
    }
}

uint16_t pci_get_vendor(uint8_t bus, uint8_t slot){
    uint16_t vendor = 0, device = 0;
    vendor = pci_read_config(bus, slot, 0, 0);
    if(vendor != 0xffff){
        device = pci_read_config(bus, slot, 0, 2);
        uint16_t header = pci_read_config(bus, slot, 0, 0xe);
        uint16_t class = pci_read_config(bus, slot, 0, 0xa);
        mlog(MODULE_NAME, "Device found! Vendor: %x, Device: %x, Class: %x, Header: %x\n", MLOG_PRINT, vendor, device, class, header);
        if(header & 0x80){
            pci_read_funcs(bus, slot);
        }
        pci_make_file(class, bus, slot, 0);
    }
    return vendor;
}

void pci_enumerate_bus(uint8_t bus){
    for(uint32_t i = 0; i < 32; i++){
        uint32_t vendor = pci_get_vendor(bus, i);
    }
}

void pci_init(){
    mlog(MODULE_NAME, "Enumerating PCI Buses\n", MLOG_PRINT);
    
    vfile_t *file = fcreate("/dev/pci/", FS_FILE_IS_DIR);
    fcreate("/dev/pci/disk", FS_FILE_IS_DIR);
    fcreate("/dev/pci/net", FS_FILE_IS_DIR);
    fcreate("/dev/pci/video", FS_FILE_IS_DIR);
    fcreate("/dev/pci/bridge", FS_FILE_IS_DIR);
    for(uint32_t i = 0 ; i < 256; i++){
        pci_enumerate_bus(i);
    }
}