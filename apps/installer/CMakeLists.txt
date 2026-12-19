# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Board sp1 + SDK come from the sp-1ral Zephyr module. Linked at 0x30000 like any app.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_installer)

# launcher/src/core.c: the same crc32, sha256 and header check the launcher uses.
target_sources(app PRIVATE src/main.c src/inst.c ../../launcher/src/core.c)
target_include_directories(app PRIVATE src ../../launcher/src)

# USB OUT in 1 KiB transfers (proto 8). Zephyr's CDC ACM class queues 64-byte RX buffers on a
# full-speed bus, so every packet is its own transfer: ISR -> udc thread -> usbd thread ->
# workqueue. With 1 KiB buffers udc_nrf.c chains the packets in its ISR and a transfer ends
# on 1 KiB or a short packet (the host rule in CONTRACTS §6). The build compiles a copy of
# the class with those two edits in place of the original; the Zephyr tree is not touched,
# and a Zephyr whose file no longer matches fails here, not on the device.
set(acm_src ${ZEPHYR_BASE}/subsys/usb/device_next/class/usbd_cdc_acm.c)
set(acm_out ${CMAKE_CURRENT_BINARY_DIR}/usbd_cdc_acm_rx1k.c)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${acm_src})
file(READ ${acm_src} acm)
foreach(edit
    "buf->size = MIN(cdc_acm_get_bulk_mps(c_data), buf->size)|(void)buf /* kept whole: 1 KiB */"
    "DT_INST_PROP(n, rx_fifo_size), USBD_MAX_BULK_MPS)|DT_INST_PROP(n, rx_fifo_size), 1024)"
    "CDC_ACM_RX_BUF_COUNT(n), USBD_MAX_BULK_MPS,|CDC_ACM_RX_BUF_COUNT(n), 1024,")
  string(REPLACE "|" ";" pair "${edit}")
  list(GET pair 0 from)
  list(GET pair 1 to)
  string(FIND "${acm}" "${from}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "installer: ${acm_src} has no '${from}' (Zephyr changed: redo the RX edit)")
  endif()
  string(REPLACE "${from}" "${to}" acm "${acm}")
endforeach()
file(WRITE ${acm_out} "${acm}")
get_target_property(usbd_srcs subsys__usb__device_next SOURCES)
list(LENGTH usbd_srcs n0)
list(FILTER usbd_srcs EXCLUDE REGEX "/usbd_cdc_acm\\.c$")
list(LENGTH usbd_srcs n1)
if(n0 EQUAL n1)
  message(FATAL_ERROR "installer: usbd_cdc_acm.c is not in subsys__usb__device_next")
endif()
list(APPEND usbd_srcs ${acm_out})
set_property(TARGET subsys__usb__device_next PROPERTY SOURCES ${usbd_srcs})
