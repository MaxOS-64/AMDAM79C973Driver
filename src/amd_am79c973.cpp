/**
 * @file amd_am79c973.cpp
 * @brief Implementation of the AMD AM79C973 Ethernet Driver
 *
 * @date 22nd October 2022
 * @author Max Tyson
 */

#include <amd_am79c973.h>

using namespace MaxOS;
using namespace MaxOS::common;
using namespace AMDAM79C973Driver;
using namespace LibNet::address;
using namespace KPI;
using namespace KPI::processes;



/**
 * @brief Constructs a new AMD_AM79C973 Ethernet driver, reads the MAC address and sets up the initialisation block and buffer descriptors
 * @param dev The PCI device descriptor for this device
 */
AMD_AM79C973::AMD_AM79C973(LibDriver::device_identification_t& device_id, LibDriver::HardwareCommunication::hardware_mapping_t& hmap)
: UserInterruptHandler(hmap.irq),
  EthernetServer(this),
  mac_address_0_port(hmap.ranges[0].address_base),
  mac_address_2_port(hmap.ranges[0].address_base + 0x02),
  mac_address_4_port(hmap.ranges[0].address_base + 0x04),
  register_data_port(hmap.ranges[0].address_base + 0x10),
  register_address_port(hmap.ranges[0].address_base + 0x12),
  bus_control_register_data_port(hmap.ranges[0].address_base + 0x16),
  reset_port(hmap.ranges[0].address_base + 0x14)
{

    // Reset device
    {
        klog("AMD: constructor entered\n");

        klog("AMD: resetting device\n");
        reset_port.read();
        klog("AMD: reset read complete\n");

        reset_port.write(0);
        klog("AMD: reset write complete\n");

        klog("AMD: sleeping\n");
        sleep(10);
        klog("AMD: sleep complete\n");

        klog("AMD: initialising\n");
        initalise();
        klog("AMD: initialise complete\n");

        klog("AMD: activating\n");
        activate();
        klog("AMD: activate complete\n");
    }

}

AMD_AM79C973::~AMD_AM79C973() = default;

void AMD_AM79C973::initalise() {

	// Reset state
    current_send_buffer = 0;
    current_recv_buffer = 0;
    active = false;
    init_done = false;

    // The card needs physical addresses
    m_dma = (dma_region_t*) allocate_dma(sizeof(dma_region_t), &m_dma_physical);
    ASSERT(m_dma != nullptr, "Could not allocate DMA memory for the card");

	// Get the MAC addresses (split up in little endian order)
	uint64_t mac_0 = mac_address_0_port.read() % 256;
	uint64_t mac_1 = mac_address_0_port.read() / 256;
	uint64_t mac_2 = mac_address_2_port.read() % 256;
	uint64_t mac_3 = mac_address_2_port.read() / 256;
	uint64_t mac_4 = mac_address_4_port.read() % 256;
	uint64_t mac_5 = mac_address_4_port.read() / 256;

	// Combine MAC addresses into one 48 bit number
	own_mac = MediaAccessControlAddress(mac_0, mac_1, mac_2, mac_3, mac_4, mac_5);

    // Set the device to 32 bit mode
	register_address_port.write(20);
	bus_control_register_data_port.write(0x102);

	// Reset the stop bit (tell device it's not supposed to be reset now)
	register_address_port.write(0);
	register_data_port.write(0x04);

	// Set the initialization block so that its not in promiscuous mode (ie only listen to packets address to this device)
    m_dma->init_block.mode = 0x0000;
    m_dma->init_block.reserved1 = 0;
    m_dma->init_block.num_send_buffers = 3;
    m_dma->init_block.reserved2 = 0;
    m_dma->init_block.num_recv_buffers = 3;
    m_dma->init_block.physical_address = own_mac.raw_address();
    m_dma->init_block.reserved3 = 0;
    m_dma->init_block.logical_address = 0;

	// Set Buffer descriptors memory (aligned to 16 btyes)
    send_buffer_descr = m_dma->send_descr;
    recv_buffer_descr = m_dma->recv_descr;
    m_dma->init_block.send_buffer_descr_address = to_physical(send_buffer_descr);
    m_dma->init_block.recv_buffer_descr_address = to_physical(recv_buffer_descr);

	for(uint8_t i = 0; i < RING_LENGTH; i++) {

	    // Send (owned by the driver until a packet is queued)
	    send_buffer_descr[i].address = to_physical(m_dma->send_buffers[i]);
	    send_buffer_descr[i].flags   = DESC_RESERVED | desc_size(BUFFER_SIZE);
	    send_buffer_descr[i].flags2  = 0;
	    send_buffer_descr[i].avail   = 0;

	    // Receive (owned by the card so it can fill them)
	    recv_buffer_descr[i].address = to_physical(m_dma->recv_buffers[i]);
	    recv_buffer_descr[i].flags   = DESC_OWNED_BY_HARDWARE | DESC_RESERVED | desc_size(BUFFER_SIZE);
	    recv_buffer_descr[i].flags2  = 0;
	    recv_buffer_descr[i].avail   = 0;
	}

	// Move initialization block into device (high and low portions)
    uint32_t init_block_address = to_physical(&m_dma->init_block);
    register_address_port.write(1);
    register_data_port.write(init_block_address & 0xFFFF);
    register_address_port.write(2);
    register_data_port.write((init_block_address >> 16) & 0xFFFF);

}

/**
 * @brief Activates the device and starts it
 */
void AMD_AM79C973::activate() {

    // Tell the device to start and wait for it to complete
	init_done = false;
	register_address_port.write(0);
	register_data_port.write(0x41);

    // Wait for the device to start
    register_address_port.write(0);
    for (uint32_t attempt = 0; attempt < 1000 && !(register_data_port.read() & 0x0100); attempt++)
        yield();

    if (!(register_data_port.read() & 0x0100)) {
        klog("AMD AM79C973: card never finished initialising\n");
        return;
    }
    init_done = true;

    // Get current config
    // Get current config
	register_address_port.write(4);
	uint32_t temp = register_data_port.read();

    // Enable auto padding and auto stripping (ie let hardware handle mmu sizes and ensure only payload reaches the driver)
	register_address_port.write(4);
	register_data_port.write(temp | 0xC00);

    // Mark setup as complete
	register_address_port.write(0);
	register_data_port.write(0x42);
	active = true;
}

/**
 * @brief Handle a interrupt fired by the device
 *
 * @note Note to future self, may want to nicley put into a switch case. Dont as multiple errors can occur at the same time
*/
void AMD_AM79C973::handle_interrupt() {

	// Read status of the interrupt
	register_address_port.write(0);
	uint32_t temp = register_data_port.read();

	// Errors
	if((temp & 0x8000) == 0x8000)
		klog("device error: ");
	if((temp & 0x2000) == 0x2000)
		klog("%hCOLLISION ERROR\n");
	if((temp & 0x1000) == 0x1000)
		klog("%MISSED FRAME\n");
	if((temp & 0x0800) == 0x0800)
		klog("%MEMORY ERROR\n");

	// Responses
	if((temp & 0x0400) == 0x0400)
	    fetch_data_received();

	if((temp & 0x0200) == 0x0200)
	    fetch_data_sent();

	if((temp & 0x0100) == 0x0100)
	    init_done = true;

	// Mark the interrupt as handled
	register_address_port.write(0);
	register_data_port.write(temp);
}



/**
 * @brief Send a packet of data
 *
 * @param data The buffer to send
 *
 */
void AMD_AM79C973::send(byte_span_t data) {

    // Driver should not have marked device as active before it is ready
    ASSERT(active, "Attempt to send data before device has finished activating");
    ASSERT(data.size <= 1518, "Attempt to send payload lager than 1518 bytes");

    // Card still owns the next descriptor: ring is full
    auto& descriptor = send_buffer_descr[current_send_buffer];
    if (descriptor.flags & DESC_OWNED_BY_HARDWARE) {
        klog("AMD AM79C973: send ring full, dropping packet\n");
        return;
    }

    // Get the next available buffer
	int send_descriptor = current_send_buffer;
	current_send_buffer = (current_send_buffer + 1) % 8;

	// Copy the data into the send buffer and mark that its now in use
    memcpy(m_dma->send_buffers[current_send_buffer], data.data, data.size);
    current_send_buffer = (current_send_buffer + 1) % RING_LENGTH;

    // Clear any errors and mark the packet as not split (start & end in this buffer) and denote the size of the packet
	send_buffer_descr[send_descriptor].flags2 = 0;
	send_buffer_descr[send_descriptor].flags = DESC_OWNED_BY_HARDWARE | DESC_START_AND_END | DESC_RESERVED | desc_size(data.size);

    // Tell the device to send the contents of the buffer
	register_address_port.write(0);
	register_data_port.write(0x48);
}

uint32_t AMD_AM79C973::to_physical(void* address) {
    return (uint32_t)(m_dma_physical + ((uintptr_t)address - (uintptr_t)m_dma));
}

void AMD_AM79C973::fetch_data_received() {

    // Loop through all the buffers in the ring that have been handed back to the driver
    for (; (recv_buffer_descr[current_recv_buffer].flags & DESC_OWNED_BY_HARDWARE) == 0; current_recv_buffer = (current_recv_buffer + 1) % RING_LENGTH) {

        auto& descriptor = recv_buffer_descr[current_recv_buffer];

        // Only handle packets without errors
        if (!(descriptor.flags & DESC_ERROR) && (descriptor.flags & DESC_START_AND_END) == DESC_START_AND_END) {

            // If it is an ethernet 2 packet then remove the checksum
            uint32_t size = descriptor.flags2 & DESC_SIZE_MASK;
            if (size > 64)
                size -= 4;

            fire_on_data_received({m_dma->recv_buffers[current_recv_buffer], size});
            //@todo: (also copy so can hand back right away?

        }

        // Hand the descriptor back to the card
        descriptor.flags2 = 0;
        descriptor.flags  = DESC_OWNED_BY_HARDWARE | DESC_RESERVED | desc_size(BUFFER_SIZE);
	}
}

void AMD_AM79C973::fetch_data_sent() {

    // Can't do

}



/**
 * @brief This function gets the MAC address
 *
 * @return The MAC address
 */
uint64_t AMD_AM79C973::get_mac_address() {

    ASSERT(own_mac.raw_address() != 0, "attempt to read mac address before init done");
	return own_mac.raw_address();
}

