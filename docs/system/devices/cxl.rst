Compute Express Link (CXL)
==========================
From the view of a single host, CXL is an interconnect standard that
targets accelerators and memory devices attached to a CXL host.
This description will focus on those aspects visible either to
software running on a QEMU emulated host or to the internals of
functional emulation. As such, it will skip over many of the
electrical and protocol elements that would be more of interest
for real hardware and will dominate more general introductions to CXL.
It will also completely ignore the fabric management aspects of CXL
by considering only a single host and a static configuration.

CXL shares many concepts and much of the infrastructure of PCI Express,
with CXL Host Bridges, which have CXL Root Ports which may be directly
attached to CXL or PCI End Points. Alternatively there may be CXL Switches
with CXL and PCI Endpoints attached below them.  In many cases additional
control and capabilities are exposed via PCI Express interfaces.
This sharing of interfaces and hence emulation code is reflected
in how the devices are emulated in QEMU. In most cases the various
CXL elements are built upon an equivalent PCIe devices.

CXL devices support the following interfaces:

* Most conventional PCIe interfaces

  - Configuration space access
  - BAR mapped memory accesses used for registers and mailboxes.
  - MSI/MSI-X
  - AER
  - DOE mailboxes
  - IDE
  - Many other PCI express defined interfaces..

* Memory operations

  - Equivalent of accessing DRAM / NVDIMMs. Any access / feature
    supported by the host for normal memory should also work for
    CXL attached memory devices.

* Cache operations. The are mostly irrelevant to QEMU emulation as
  QEMU is not emulating a coherency protocol. Any emulation related
  to these will be device specific and is out of the scope of this
  document.

CXL 2.0 Device Types
--------------------
CXL 2.0 End Points are often categorized into three types.

**Type 1:** These support coherent caching of host memory.  Example might
be a crypto accelerators.  May also have device private memory accessible
via means such as PCI memory reads and writes to BARs.

**Type 2:** These support coherent caching of host memory and host
managed device memory (HDM) for which the coherency protocol is managed
by the host. This is a complex topic, so for more information on CXL
coherency see the CXL 2.0 specification.

**Type 3 Memory devices:**  These devices act as a means of attaching
additional memory (HDM) to a CXL host including both volatile and
persistent memory. The CXL topology may support interleaving across a
number of Type 3 memory devices using HDM Decoders in the host, host
bridge, switch upstream port and endpoints.

Scope of CXL emulation in QEMU
------------------------------
The focus of CXL emulation is CXL revision 2.0 and later. Earlier CXL
revisions defined a smaller set of features, leaving much of the control
interface as implementation defined or device specific, making generic
emulation challenging with host specific firmware being responsible
for setup and the Endpoints being presented to operating systems
as Root Complex Integrated End Points. CXL rev 2.0 looks a lot
more like PCI Express, with fully specified discoverability
of the CXL topology.

CXL System components
----------------------
A CXL system is made up a Host with a number of 'standard components'
the control and capabilities of which are discoverable by system software
using means described in the CXL 2.0 specification.

CXL Fixed Memory Windows (CFMW)
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
A CFMW consists of a particular range of Host Physical Address space
which is routed to particular CXL Host Bridges.  At time of generic
software initialization it will have a particularly interleaving
configuration and associated Quality of Service Throttling Group (QTG).
This information is available to system software, when making
decisions about how to configure interleave across available CXL
memory devices.  It is provide as CFMW Structures (CFMWS) in
the CXL Early Discovery Table, an ACPI table.

Note: QTG 0 is the only one currently supported in QEMU.

CXL Host Bridge (CXL HB)
~~~~~~~~~~~~~~~~~~~~~~~~
A CXL host bridge is similar to the PCIe equivalent, but with a
specification defined register interface called CXL Host Bridge
Component Registers (CHBCR). The location of this CHBCR MMIO
space is described to system software via a CXL Host Bridge
Structure (CHBS) in the CEDT ACPI table.  The actual interfaces
are identical to those used for other parts of the CXL hierarchy
as CXL Component Registers in PCI BARs.

Interfaces provided include:

* Configuration of HDM Decoders to route CXL Memory accesses with
  a particularly Host Physical Address range to the target port
  below which the CXL device servicing that address lies.  This
  may be a mapping to a single Root Port (RP) or across a set of
  target RPs.

CXL Root Ports (CXL RP)
~~~~~~~~~~~~~~~~~~~~~~~
A CXL Root Port serves the same purpose as a PCIe Root Port.
There are a number of CXL specific Designated Vendor Specific
Extended Capabilities (DVSEC) in PCIe Configuration Space
and associated component register access via PCI bars.

CXL Switch
~~~~~~~~~~
Here we consider a simple CXL switch with only a single
virtual hierarchy. Whilst more complex devices exist, their
visibility to a particular host is generally the same as for
a simple switch design. Hosts often have no awareness
of complex rerouting and device pooling, they simply see
devices being hot added or hot removed.

A CXL switch has a similar architecture to those in PCIe,
with a single upstream port, internal PCI bus and multiple
downstream ports.

Both the CXL upstream and downstream ports have CXL specific
DVSECs in configuration space, and component registers in PCI
BARs.  The Upstream Port has the configuration interfaces for
the HDM decoders which route incoming memory accesses to the
appropriate downstream port.

A CXL switch is created in a similar fashion to PCI switches
by creating an upstream port (cxl-upstream) and a number of
downstream ports on the internal switch bus (cxl-downstream).

Switch Mailbox CCI
~~~~~~~~~~~~~~~~~~
A switch may expose a Component Command Interface (CCI) to the host
as a mailbox in a PCIe function of its own (CXL r4.0 Section 7.2.9),
with the class code of an FM Mailbox CCI, 0C0Bh (CXL r4.0 Section
8.1.13.1). It is created with cxl-switch-mailbox-cci, whose ``target``
is the switch's upstream port. It may be a further function of the
upstream port, as in::

  -device cxl-upstream,port=2,bus=root_port0,id=us0,addr=0.0,multifunction=on \
  -device cxl-switch-mailbox-cci,bus=root_port0,addr=0.1,target=us0 \

The CCI carries Identify, Background Operation Status and Abort, Get
and Set Timestamp, Get Supported Logs, Get Log, Identify Switch Device,
Get Physical Port State, Physical Port Control and Tunnel Management
Command, which reaches the FM-owned LD of a Type 3 device below a
downstream port.

CXL Memory Devices - Type 3
~~~~~~~~~~~~~~~~~~~~~~~~~~~
CXL type 3 devices use a PCI class code and are intended to be supported
by a generic operating system driver. They have HDM decoders
though in these EP devices, the decoder is responsible not for
routing but for translation of the incoming host physical address (HPA)
into a Device Physical Address (DPA).

CXL Memory Interleave
---------------------
To understand the interaction of different CXL hardware components which
are emulated in QEMU, let us consider a memory read in a fully configured
CXL topology.  Note that system software is responsible for configuration
of all components with the exception of the CFMWs. System software is
responsible for allocating appropriate ranges from within the CFMWs
and exposing those via normal memory configurations as would be done
for system RAM.

Example system topology. x marks the match in each decoder level::

  |<------------------SYSTEM PHYSICAL ADDRESS MAP (1)----------------->|
  |    __________   __________________________________   __________    |
  |   |          | |                                  | |          |   |
  |   | CFMW 0   | |  CXL Fixed Memory Window 1       | | CFMW 2   |   |
  |   | HB0 only | |  Configured to interleave memory | | HB1 only |   |
  |   |          | |  memory accesses across HB0/HB1  | |          |   |
  |   |__________| |_____x____________________________| |__________|   |
           |             |                     |             |
           |             |                     |             |
           |             |                     |             |
           |       Interleave Decoder          |             |
           |       Matches this HB             |             |
           \_____________|                     |_____________/
               __________|__________      _____|_______________
              |                     |    |                     |
       (2)    | CXL HB 0            |    | CXL HB 1            |
              | HB IntLv Decoders   |    | HB IntLv Decoders   |
              | PCI/CXL Root Bus 0c |    | PCI/CXL Root Bus 0d |
              |                     |    |                     |
              |___x_________________|    |_____________________|
                  |                |       |               |
                  |                |       |               |
       A HB 0 HDM Decoder          |       |               |
       matches this Port           |       |               |
                  |                |       |               |
       ___________|___   __________|__   __|_________   ___|_________
   (3)|  Root Port 0  | | Root Port 1 | | Root Port 2| | Root Port 3 |
      |  Appears in   | | Appears in  | | Appears in | | Appear in   |
      |  PCI topology | | PCI topology| | PCI topo   | | PCI topo    |
      |  as 0c:00.0   | | as 0c:01.0  | | as de:00.0 | | as de:01.0  |
      |_______________| |_____________| |____________| |_____________|
            |                  |               |              |
            |                  |               |              |
       _____|_________   ______|______   ______|_____   ______|_______
   (4)|     x         | |             | |            | |              |
      | CXL Type3 0   | | CXL Type3 1 | | CXL type3 2| | CLX Type 3 3 |
      |               | |             | |            | |              |
      | PMEM0(Vol LSA)| | PMEM1 (...) | | PMEM2 (...)| | PMEM3 (...)  |
      | Decoder to go | |             | |            | |              |
      | from host PA  | | PCI 0e:00.0 | | PCI df:00.0| | PCI e0:00.0  |
      | to device PA  | |             | |            | |              |
      | PCI as 0d:00.0| |             | |            | |              |
      |_______________| |_____________| |____________| |______________|

Notes:

(1) **3 CXL Fixed Memory Windows (CFMW)** corresponding to different
    ranges of the system physical address map.  Each CFMW has
    particular interleave setup across the CXL Host Bridges (HB)
    CFMW0 provides uninterleaved access to HB0, CFMW2 provides
    uninterleaved access to HB1. CFMW1 provides interleaved memory access
    across HB0 and HB1.

(2) **Two CXL Host Bridges**. Each of these has 2 CXL Root Ports and
    programmable HDM decoders to route memory accesses either to
    a single port or interleave them across multiple ports.
    A complex configuration here, might be to use the following HDM
    decoders in HB0. HDM0 routes CFMW0 requests to RP0 and hence
    part of CXL Type3 0. HDM1 routes CFMW0 requests from a
    different region of the CFMW0 PA range to RP1 and hence part
    of CXL Type 3 1.  HDM2 routes yet another PA range from within
    CFMW0 to be interleaved across RP0 and RP1, providing 2 way
    interleave of part of the memory provided by CXL Type3 0 and
    CXL Type 3 1. HDM3 routes those interleaved accesses from
    CFMW1 that target HB0 to RP 0 and another part of the memory of
    CXL Type 3 0 (as part of a 2 way interleave at the system level
    across for example CXL Type3 0 and CXL Type3 2).
    HDM4 is used to enable system wide 4 way interleave across all
    the present CXL type3 devices, by interleaving those (interleaved)
    requests that HB0 receives from CFMW1 across RP 0 and
    RP 1 and hence to yet more regions of the memory of the
    attached Type3 devices.  Note this is a representative subset
    of the full range of possible HDM decoder configurations in this
    topology.

(3) **Four CXL Root Ports.** In this case the CXL Type 3 devices are
    directly attached to these ports.

(4) **Four CXL Type3 memory expansion devices.**  These will each have
    HDM decoders, but in this case rather than performing interleave
    they will take the Host Physical Addresses of accesses and map
    them to their own local Device Physical Address Space (DPA).

Example topology involving a switch::

  |<------------------SYSTEM PHYSICAL ADDRESS MAP (1)----------------->|
  |    __________   __________________________________   __________    |
  |   |          | |                                  | |          |   |
  |   | CFMW 0   | |  CXL Fixed Memory Window 1       | | CFMW 2   |   |
  |   | HB0 only | |  Configured to interleave memory | | HB1 only |   |
  |   |          | |  memory accesses across HB0/HB1  | |          |   |
  |   |____x_____| |__________________________________| |__________|   |
           |             |                     |             |
           |             |                     |             |
           |             |                     |
  Interleave Decoder     |                     |             |
   Matches this HB       |                     |             |
           \_____________|                     |_____________/
               __________|__________      _____|_______________
              |                     |    |                     |
              | CXL HB 0            |    | CXL HB 1            |
              | HB IntLv Decoders   |    | HB IntLv Decoders   |
              | PCI/CXL Root Bus 0c |    | PCI/CXL Root Bus 0d |
              |                     |    |                     |
              |___x_________________|    |_____________________|
                  |              |          |               |
                  |
       A HB 0 HDM Decoder
       matches this Port
       ___________|___
      |  Root Port 0  |
      |  Appears in   |
      |  PCI topology |
      |  as 0c:00.0   |
      |___________x___|
                  |
                  |
                  \_____________________
                                        |
                                        |
            ---------------------------------------------------
           |    Switch 0  USP as PCI 0d:00.0                   |
           |    USP has HDM decoder which direct traffic to    |
           |    appropriate downstream port                    |
           |    Switch BUS appears as 0e                       |
           |x__________________________________________________|
            |                  |               |              |
            |                  |               |              |
       _____|_________   ______|______   ______|_____   ______|_______
   (4)|     x         | |             | |            | |              |
      | CXL Type3 0   | | CXL Type3 1 | | CXL type3 2| | CLX Type 3 3 |
      |               | |             | |            | |              |
      | PMEM0(Vol LSA)| | PMEM1 (...) | | PMEM2 (...)| | PMEM3 (...)  |
      | Decoder to go | |             | |            | |              |
      | from host PA  | | PCI 10:00.0 | | PCI 11:00.0| | PCI 12:00.0  |
      | to device PA  | |             | |            | |              |
      | PCI as 0f:00.0| |             | |            | |              |
      |_______________| |_____________| |____________| |______________|

Example command lines
---------------------
A very simple setup with just one directly attached CXL Type 3 Persistent Memory device::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-file,id=cxl-mem1,share=on,mem-path=/tmp/cxltest.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa1,share=on,mem-path=/tmp/lsa.raw,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port13,chassis=0,slot=2 \
  -device cxl-type3,bus=root_port13,persistent-memdev=cxl-mem1,lsa=cxl-lsa1,id=cxl-pmem0,sn=0x1 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G

A very simple setup with just one directly attached CXL Type 3 Volatile Memory device::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-ram,id=vmem0,share=on,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port13,chassis=0,slot=2 \
  -device cxl-type3,bus=root_port13,volatile-memdev=vmem0,id=cxl-vmem0 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G

The same volatile setup may optionally include an LSA region::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-ram,id=vmem0,share=on,size=256M \
  -object memory-backend-file,id=cxl-lsa0,share=on,mem-path=/tmp/lsa.raw,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port13,chassis=0,slot=2 \
  -device cxl-type3,bus=root_port13,volatile-memdev=vmem0,lsa=cxl-lsa0,id=cxl-vmem0 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G

A setup suitable for 4 way interleave. Only one fixed window provided, to enable 2 way
interleave across 2 CXL host bridges.  Each host bridge has 2 CXL Root Ports, with
the CXL Type3 device directly attached (no switches).::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-file,id=cxl-mem1,share=on,mem-path=/tmp/cxltest.raw,size=256M \
  -object memory-backend-file,id=cxl-mem2,share=on,mem-path=/tmp/cxltest2.raw,size=256M \
  -object memory-backend-file,id=cxl-mem3,share=on,mem-path=/tmp/cxltest3.raw,size=256M \
  -object memory-backend-file,id=cxl-mem4,share=on,mem-path=/tmp/cxltest4.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa1,share=on,mem-path=/tmp/lsa.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa2,share=on,mem-path=/tmp/lsa2.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa3,share=on,mem-path=/tmp/lsa3.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa4,share=on,mem-path=/tmp/lsa4.raw,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device pxb-cxl,bus_nr=222,bus=pcie.0,id=cxl.2 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port13,chassis=0,slot=2 \
  -device cxl-type3,bus=root_port13,persistent-memdev=cxl-mem1,lsa=cxl-lsa1,id=cxl-pmem0,sn=0x1 \
  -device cxl-rp,port=1,bus=cxl.1,id=root_port14,chassis=0,slot=3 \
  -device cxl-type3,bus=root_port14,persistent-memdev=cxl-mem2,lsa=cxl-lsa2,id=cxl-pmem1,sn=0x2 \
  -device cxl-rp,port=0,bus=cxl.2,id=root_port15,chassis=0,slot=5 \
  -device cxl-type3,bus=root_port15,persistent-memdev=cxl-mem3,lsa=cxl-lsa3,id=cxl-pmem2,sn=0x3 \
  -device cxl-rp,port=1,bus=cxl.2,id=root_port16,chassis=0,slot=6 \
  -device cxl-type3,bus=root_port16,persistent-memdev=cxl-mem4,lsa=cxl-lsa4,id=cxl-pmem3,sn=0x4 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.targets.1=cxl.2,cxl-fmw.0.size=4G,cxl-fmw.0.interleave-granularity=8k

An example of 4 devices below a switch suitable for 1, 2 or 4 way interleave::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-file,id=cxl-mem0,share=on,mem-path=/tmp/cxltest.raw,size=256M \
  -object memory-backend-file,id=cxl-mem1,share=on,mem-path=/tmp/cxltest1.raw,size=256M \
  -object memory-backend-file,id=cxl-mem2,share=on,mem-path=/tmp/cxltest2.raw,size=256M \
  -object memory-backend-file,id=cxl-mem3,share=on,mem-path=/tmp/cxltest3.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa0,share=on,mem-path=/tmp/lsa0.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa1,share=on,mem-path=/tmp/lsa1.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa2,share=on,mem-path=/tmp/lsa2.raw,size=256M \
  -object memory-backend-file,id=cxl-lsa3,share=on,mem-path=/tmp/lsa3.raw,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port0,chassis=0,slot=0 \
  -device cxl-rp,port=1,bus=cxl.1,id=root_port1,chassis=0,slot=1 \
  -device cxl-upstream,bus=root_port0,id=us0 \
  -device cxl-downstream,port=0,bus=us0,id=swport0,chassis=0,slot=4 \
  -device cxl-type3,bus=swport0,persistent-memdev=cxl-mem0,lsa=cxl-lsa0,id=cxl-pmem0,sn=0x1 \
  -device cxl-downstream,port=1,bus=us0,id=swport1,chassis=0,slot=5 \
  -device cxl-type3,bus=swport1,persistent-memdev=cxl-mem1,lsa=cxl-lsa1,id=cxl-pmem1,sn=0x2 \
  -device cxl-downstream,port=2,bus=us0,id=swport2,chassis=0,slot=6 \
  -device cxl-type3,bus=swport2,persistent-memdev=cxl-mem2,lsa=cxl-lsa2,id=cxl-pmem2,sn=0x3 \
  -device cxl-downstream,port=3,bus=us0,id=swport3,chassis=0,slot=7 \
  -device cxl-type3,bus=swport3,persistent-memdev=cxl-mem3,lsa=cxl-lsa3,id=cxl-pmem3,sn=0x4 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G,cxl-fmw.0.interleave-granularity=4k

An example of a mixed configuration across two host bridges, each with its
own CXL window. Below cxl.1, two type3 volatile devices behind a switch use
HDM-DB for coherence, which requires operating in Flit mode and a window
that permits the device-coherent Back-Invalidate model. Below cxl.2, two
plain host-only devices are directly attached and use the default window.
Because a window targets a host bridge, giving each coherency model its own
bridge keeps the window-to-device mapping explicit::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-ram,id=cxl-mem0,share=on,size=256M \
  -object memory-backend-ram,id=cxl-mem1,share=on,size=256M \
  -object memory-backend-ram,id=cxl-mem2,share=on,size=256M \
  -object memory-backend-ram,id=cxl-mem3,share=on,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port0,chassis=0,slot=0 \
  -device cxl-upstream,bus=root_port0,id=us0,x-256b-flit=on \
  -device cxl-downstream,port=0,bus=us0,id=swport0,chassis=0,slot=4 \
  -device cxl-type3,bus=swport0,volatile-memdev=cxl-mem0,id=cxl-vmem0,sn=0x1,x-256b-flit=on,hdm-db=on \
  -device cxl-downstream,port=1,bus=us0,id=swport1,chassis=0,slot=5 \
  -device cxl-type3,bus=swport1,volatile-memdev=cxl-mem1,id=cxl-vmem1,sn=0x2,x-256b-flit=on,hdm-db=on \
  -device pxb-cxl,bus_nr=222,bus=pcie.0,id=cxl.2 \
  -device cxl-rp,port=0,bus=cxl.2,id=root_port1,chassis=0,slot=6 \
  -device cxl-type3,bus=root_port1,volatile-memdev=cxl-mem2,id=cxl-vmem2,sn=0x3 \
  -device cxl-rp,port=1,bus=cxl.2,id=root_port2,chassis=0,slot=7 \
  -device cxl-type3,bus=root_port2,volatile-memdev=cxl-mem3,id=cxl-vmem3,sn=0x4 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G,cxl-fmw.0.interleave-granularity=4k,cxl-fmw.0.back-invalidate=on,cxl-fmw.1.targets.0=cxl.2,cxl-fmw.1.size=4G,cxl-fmw.1.interleave-granularity=4k

A simple arm/virt example featuring a single direct connected CXL Type 3
Volatile Memory device::

  qemu-system-aarch64 -M virt,gic-version=3,cxl=on -m 4g,maxmem=8g,slots=4 -cpu max -smp 4 \
  ...
  -object memory-backend-ram,id=vmem0,share=on,size=256M \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port13,chassis=0,slot=2 \
  -device cxl-type3,bus=root_port13,volatile-memdev=vmem0,id=cxl-vmem0 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G

PBR fabrics
-----------
A CXL fabric may route by the PBR ID (PID) of its ports rather than by
the PCIe hierarchy (Port Based Routing, PBR, CXL r4.0 Section 7.7). A
Fabric Manager (FM) claims each PBR component of the fabric and assigns
it a PID. QEMU models PBR switches as seen by a single host, and the
PBR links between them. The host sees the same switch as without PBR,
and does not see the switches linked to it. The FM uses the switch's
Switch Mailbox CCI.

A PBR switch is created with cxl-pbr-switch, which sits on no bus.
Its upstream port names it with ``pbr-switch``, and so it must come
before that port on the command line::

  qemu-system-x86_64 -M q35,cxl=on -m 4G,maxmem=8G,slots=8 -smp 4 \
  ...
  -object memory-backend-ram,id=vmem0,share=on,size=256M \
  -object memory-backend-ram,id=vmem1,share=on,size=256M \
  -device cxl-pbr-switch,id=pbr0,sn=0x5000 \
  -device pxb-cxl,bus_nr=12,bus=pcie.0,id=cxl.1 \
  -device cxl-rp,port=0,bus=cxl.1,id=root_port0,chassis=0,slot=2 \
  -device cxl-upstream,port=2,sn=0x1234,bus=root_port0,id=us0,addr=0.0,multifunction=on,pbr-switch=pbr0 \
  -device cxl-switch-mailbox-cci,bus=root_port0,addr=0.1,target=us0 \
  -device cxl-downstream,port=0,bus=us0,id=swport0,chassis=0,slot=4 \
  -device cxl-downstream,port=1,bus=us0,id=swport1,chassis=0,slot=5 \
  -device cxl-type3,bus=swport0,volatile-memdev=vmem0,id=cxl-vmem0,sn=0x1 \
  -device cxl-type3,bus=swport1,volatile-memdev=vmem1,id=cxl-vmem1,sn=0x2 \
  -M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G

An upstream port of a PBR switch connected to a CXL root port (CXL r4.0
Section 7.7.5) is a Host Edge Port, and the upstream port of a VCS of
the switch. A switch may have several, one per VCS, for as many hosts,
or root ports, each with downstream ports of its own (CXL r4.0 Section
7.7.6.1). The ``vcs-id`` property of cxl-upstream gives the ID of its
VCS, below 16. By default, it is the lowest ID that no upstream port
named before it on the command line has. Two upstream ports with the
same ID are an error, as is ``vcs-id`` on an upstream port that names
no PBR switch. The physical port numbers of all the VCSs of a switch
are one namespace. A switch with no upstream port is only reached over
PBR links, as described under PBR links. The upstream ports of a PBR
switch cannot be hotplugged, as its targets are found when the machine
is built.

Its Switch Mailbox CCI carries the PBR Component Command Set (CXL r4.0
Section 8.2.10.8) as well as the commands of any switch:

* Identify PBR Component reports the PID of the switch and the FMs
  registered with it, FFFh where none.
* Claim Ownership registers the primary and secondary FMs, assigns the
  PID of the switch, and promotes the secondary FM.
* Read CDAT returns, for Target PID FFFh or the PID of the switch, the
  CDAT of the upstream port that the CCI is a function of, as the host
  reads it over DOE. The routing path CDAT that a GAE produces for
  G-FAM is not modeled, so any other Target PID is Invalid Input.

The PID and the FM registrations belong to the switch, and apply to all
its CCIs (CXL r4.0 Section 8.2.10.8.2). Type 3 devices are not PBR
components: they have no PID and no FM registered.

The spec does not say how a switch tells which FM sent a request that
did not arrive over a PBR link. QEMU takes each CCI of the switch to be
used by one FM: the one that last registered as, or was promoted to,
primary FM through it. A request that Fabric Crawl Out carries to the
switch comes from the FM that sent the Fabric Crawl Out, as described
under Fabric Crawl Out.
FMs sharing a CCI cannot be told apart. Only one cxl-switch-mailbox-cci
may target the upstream port of a PBR switch, as all the functions
targeting a port share its CCI, and it cannot be hotplugged, though the
guest may unplug it by powering off its slot. Its
``x-ingress-fm-pid`` property, for testing only, sets the PID of the FM
taken to use the CCI after reset.

The PID and FM registrations are cleared when the machine is reset, but
not when the guest resets the switch or the devices below it. The spec
does not say whether they survive a reset. They are in the migration
stream of the cxl-pbr-switch device.

Management of a PBR switch requires that a primary FM is registered
(CXL r4.0 Section 7.7.12.2). From any FM other than the primary FM, the
secondary FM included until it is promoted, and so from every FM until
one claims the switch, a CCI of the switch accepts only Identify, Get
Supported Logs, Get Log, Identify PBR Component and Claim Ownership. Any
other command fails with Unsupported, whatever its payload. The spec
says Unsupported Request, a PCIe completion status, which QEMU reports
with the CCI return code Unsupported (0003h).

To such an FM, Get Supported Logs reports the Command Effects Log, the
only log of the switch, with the size of the five entries it then lists,
one for each of these commands. Get Log returns that view of the log,
and Invalid Input for any Offset and Length beyond its end. Get Log of
any other log is Invalid Log, as from the primary FM. Once an FM
registers as primary FM with Claim Ownership operation 00h, every
command is accepted from it and the log lists them all. Machine reset
unregisters it.

Linking a switch to a cxl-pbr-switch therefore changes how its Switch
Mailbox CCI answers. Until an FM claims the switch, Identify Switch
Device, Get Physical Port State and the other switch commands fail with
Unsupported, and so does the Tunnel Management Command (opcode 5300h),
whatever the command it carries and the device it is for. A test or
script that sends such commands to an HBR switch must first claim the
switch when it is a PBR switch, and cannot reach the Type 3 devices
below it with the Tunnel Management Command, as described below. The
Type 3 devices below the switch are not PBR components: their own CCIs
are not gated.

PBR switch commands
~~~~~~~~~~~~~~~~~~~
The PBR Switch Command Set (opcodes 57xxh, CXL r4.0 Section 7.7.13) is
mandatory on the MCTP-based CCIs of a PBR switch and prohibited on its
Switch Host Mailbox (CXL r4.0 Table 8-397). QEMU has no MCTP-based CCI
for a switch, so for testing, ``x-mailbox-fmapi=on`` on cxl-pbr-switch
puts the command set on its Switch Mailbox CCI, against Table 8-397.
Without it, as on an HBR switch, the commands are Unsupported. Like any
command other than the five above, they are accepted from the primary
FM only, and listed in the Command Effects Log to it only. The
MCTP-based CCI of the switch has them, as described under PBR links.

The properties of cxl-pbr-switch describe what the commands report:

* ``num-drts``, the number of DPID Routing Tables, 1 to 16, default 1;
* ``num-rgts``, the number of Routing Group Tables, 0 to 16, default 0;
* ``rgt-size``, the entries of an RGT, a power of 2 up to 256, default
  256;
* ``host-pids``, the number of PIDs the Host Edge Port may be assigned,
  1 to 8, default 1;
* ``x-port-drt``, for testing, the DRT each physical port uses, by port
  number, as DRT indices separated by ``:``, such as ``1:0:1`` for ports
  0 and 2 to use DRT 1 and port 1 DRT 0. The ports it does not list use
  DRT 0. No command sets which DRT a port uses. It is not a list
  property, which could only be set with a JSON ``-device``, created
  after the ports that name the switch.

For instance::

  -device cxl-pbr-switch,id=pbr0,sn=0x5000,num-drts=2,num-rgts=1,rgt-size=16,x-port-drt=1:0:1,x-mailbox-fmapi=on \

The commands implemented are:

* Identify PBR Switch reports the numbers of DRTs and RGTs, the VCSs
  with a GAE, as described under Global Memory Access Endpoints, and, if
  the switch has RGTs, the Random dynamic routing mode as supported.
* Get PID Target List lists the targets to which the FM may assign
  PIDs: the edge ports of the switch, in ascending physical port order,
  with their Target ID. Each upstream port connected to a root port is
  the Host Edge Port of its VCS, and the downstream ports are
  Downstream Edge Ports. The switch's own PID is not a target. A Host Edge Port with more than one PID is
  listed once per PID, with the same Target ID and its Instance ID, and
  Start Index and the numbers of targets count these entries.
* Configure PID Assignment assigns PIDs to targets or clears them. A
  Downstream Edge Port has one PID and the Host Edge Port ``host-pids``,
  each unique within the switch: Invalid Input is returned for a PID
  that another target, or instance, has, for FFFh, for the PID of the
  switch, and for a target or instance that does not exist. The
  assignments of a request are made in order, and either all of them
  or, if one is invalid, none. Claim Ownership does not assign the
  switch the PID of a target either.
* Get Table Descriptors lists the DRTs, then the RGTs, each with the
  physical ports of the switch that use it: those that ``x-port-drt``
  gives a DRT, and, for an RGT, those that use the DRTs associated with
  it. DRT n uses RGT n, if the switch has one, and no command sets that
  either.
* Get DRT and Set DRT read and write the 4096 entries of a DRT. An entry
  may route to a physical port of the switch, or to an entry of the RGT
  of the DRT. Get DRT reports the RGT of a DRT that has none as FFh,
  which the spec does not define.
* Get RGT and Set RGT read and write the entries of an RGT, and only a
  switch with RGTs has them. The valid egress ports of an entry must be
  physical ports of the switch, and its dynamic routing mode must be
  Random, the only one supported.

Set DRT and Set RGT set the entries of a request either all or, if one
is invalid, none. Get DRT and Get RGT return no more entries than fit in
a response. QEMU routes only Fabric Crawl Out by the tables, as
described under Fabric Crawl Out: they steer no host traffic.

The targets are found when the machine is built, from the ports that
name the switch. Two ports of a PBR switch with the same physical port
number are an error, whatever their VCSs. Get Physical Port State reports the downstream
ports of a PBR switch as PBR capable, and its upstream port too when it
is 256B Flit capable (``x-256b-flit=on``), as PBR Flit mode relies on
PCIe Flit mode.

QEMU models no MLD port in a PBR switch, so a Type 3 device below one
of its downstream ports is an SLD (CXL r4.0 Table 7-113). Get Physical
Port State reports it as such, Connected Device Type 04h, where an HBR
switch reports an MLD, 05h, and a Supported LD Count of 0 for every
downstream port of a PBR switch, where an HBR switch reports 3. The
valid targets of the Tunnel Management Command of a switch are its MLD
Ports (CXL r4.0 Section 7.6.7.3.1): on a PBR switch, the command is
Invalid Input for every port, and does not reach the FM-owned LD of the
Type 3 device below it.

The PIDs of the targets are cleared on machine reset, with the PID and
the FM registrations of the switch, and every DRT entry is made Invalid
and every RGT entry 0. All are migrated.

On a PBR switch with several VCSs, Identify Switch Device reports them
all in its Active VCS Bitmask, with the physical ports and vPPBs of all
of them. Its Number of VCSs is the most the switch supports, 16, as the
spec defines it (CXL r4.0 Table 7-18), whatever VCSs the switch has. The commands of
any switch, on the Switch Mailbox CCI of any of its upstream ports,
reach the ports of all its VCSs, as the FM manages the switch as a
whole. If the guest unplugs an upstream port, its VCS and the ports
below it go: the other VCSs keep their IDs, and the ports left their
PIDs.

PBR links
~~~~~~~~~
The PBR switches of a fabric are linked by their Fabric Ports, through
Inter-Switch Links (CXL r4.0 Section 7.7.5). A link is created with
cxl-pbr-link, which, like cxl-pbr-switch, sits on no bus, and names the
switch and physical port number of each end: ``a`` and ``a-port``, ``b``
and ``b-port``. It must come after both switches on the command line.
A switch whose ports are all Fabric Ports, with no upstream port, is in
the middle of the fabric, and no host sees it (CXL r4.0 Section
7.7.6.1). For instance, two such switches, pbr1 and pbr2, each linked to
the other and to the switch pbr0 above::

  -device cxl-pbr-switch,id=pbr1,sn=0x5001 \
  -device cxl-pbr-switch,id=pbr2,sn=0x5002 \
  -device cxl-pbr-link,id=isl0,a=pbr0,a-port=8,b=pbr1,b-port=0 \
  -device cxl-pbr-link,id=isl1,a=pbr0,a-port=9,b=pbr2,b-port=0 \
  -device cxl-pbr-link,id=isl2,a=pbr1,a-port=1,b=pbr2,b-port=1

The host sees pbr0 as before. Its Fabric Ports, 8 and 9, are no PCI
devices: ISL PPBs need no PCIe enumeration (CXL r4.0 Section 7.7.11.6).

A link joins two different switches: a link from a switch to itself
fails to realize. Fabric Ports share the physical port numbers of their
switch with its upstream and downstream ports, and a number used twice
is an error. Links cannot be hotplugged, and they have no state of
their own. If the guest unplugs the upstream port of a switch, the
switch keeps its Fabric Ports.

On a PBR switch with links:

* Get PID Target List lists each Fabric Port as a target, of Target
  Type Fabric Port, in physical port order with the edge ports. Its PID,
  which Configure PID Assignment assigns, may be shared with the other
  Fabric Ports of the switch, but not with an edge port (CXL r4.0
  Section 7.7.13.4).
* A DRT or RGT entry may route to a Fabric Port.
* Identify Switch Device counts the Fabric Ports among the physical
  ports of the switch, but not among its vPPBs.
* Get Physical Port State reports a Fabric Port in state Fabric Port,
  connected to a PBR component, PBR and 256B Flit capable, with
  Connected Device Mode reserved, as it is for any port but a DSP, and
  its link up, in L0, at x16 and 64 GT/s.
* Physical Port Control does not control the PPB of a Fabric Port, an
  ISL PPB, which is not modeled: the port is Invalid Input.
* Get PBR Link Partner Info reports, for a Fabric Port, what the
  Link Partner Info that the other end of its link sends says (CXL r4.0
  Section 7.7.11.5.1): the port number at the other end, its PID, or
  FFFh until the FM assigns it one, the first 16 bytes of the Identify
  response of the other switch, VC0 as the Standard FC VC List and no
  UIO VC, as the spec does not give their encoding, and the UUIDs of
  the FMs registered with the other switch, or 0. The spec gives the
  PID of the sending port there, rather than that of the sending
  switch. QEMU sends no message on the link: the info is that of the
  other switch as it is when the command runs. It reports a GFD below a
  DSP of the switch too, as described under G-FAM devices. Any other
  port is Invalid Input.

Each cxl-pbr-switch also has an MCTP-based CCI, which FMs reach over
its PBR links (CXL r4.0 Section 7.7.11.6), and which is not a function
of its upstream port. It carries the commands that Tables 8-215 and
8-397 require on the MCTP-based CCI of a PBR switch: Identify,
Background Operation Status, Get and Set Response Message Limit, Get
Supported Logs, Get Log, the PBR Component Command Set, Identify Switch
Device, Get Physical Port State and the PBR Switch Command Set, with no
need for ``x-mailbox-fmapi``, Get Virtual CXL Switch Info, described
under Downstream Edge Switches, and, with ``gaes=on``, the GAE
Management Command Set, described under Global Memory Access Endpoints.
It is gated for FMs other than the primary
FM as the Switch Mailbox CCI is. Its maximum message payload is 1024
bytes, the most that Identify can report. On it, Identify reports the
PCIe IDs of the ``vid``, ``did``, ``ssvid`` and ``ssid`` properties of
cxl-pbr-switch, by default those that it reports on the Switch Mailbox
CCI, those of the upstream port, and the ``sn`` of the switch, which may
differ from that of the upstream port. They are the Link Partner ID that
the other end of a link reports. Read CDAT on it returns the CDAT of the
upstream port of the switch, and Invalid Input for a switch that has
none or several, as no upstream port is that of the CCI. QEMU has no MCTP transport for a switch: Fabric Crawl Out reaches
this CCI.

Downstream Edge Switches
~~~~~~~~~~~~~~~~~~~~~~~~
A host sees at most two layers of Edge Switches in a PBR fabric (CXL
r4.0 Section 7.7.6.1): the Host ES, to which its root port is connected,
and a Downstream ES, a VCS of another PBR switch, which the host sees
connected to a downstream port of its VCS in the Host ES, a vDSP,
whatever switches the fabric has between them. The upstream port of
the Downstream ES VCS is a vUSP (CXL r4.0 Section 7.7.6.4). The Host ES
and the Downstream ES are linked through any number of switches.

An upstream port of a PBR switch connected to a downstream port of
another PBR switch is a vUSP, and that downstream port is a vDSP. For
instance, with pbr0 and pbr2 above, the Type 3 device ``cxl-vmem1``
becomes a device of a Downstream ES VCS of pbr2::

  -device cxl-upstream,port=0,sn=0x1236,bus=swport1,id=vus0,addr=0.0,multifunction=on,pbr-switch=pbr2 \
  -device cxl-switch-mailbox-cci,bus=swport1,addr=0.1,target=vus0 \
  -device cxl-downstream,port=4,bus=vus0,id=vswport0,chassis=0,slot=7 \
  -device cxl-type3,bus=vswport0,volatile-memdev=vmem1,id=cxl-vmem1,sn=0x2

A vDSP and a vUSP are vPPBs of their VCSs, but no physical ports of
their switches, and they have no PIDs. Their port numbers are not used.
The downstream ports of a Downstream ES VCS are Downstream Edge Ports.
The vPPBs of a VCS are numbered as in CXL r4.0 Figure 7-6: the upstream
port is vPPB 0, and its downstream ports follow in the order of their
device and function numbers, vDSPs included. An upstream port of a PBR
switch connected to a downstream port of the same switch, or to a
downstream port of a Downstream ES VCS, which would be a third layer of
Edge Switches, is an error. QEMU warns of a vUSP that no
cxl-switch-mailbox-cci targets, as CXL r4.0 Section 7.7.6.1 requires a
Switch Mailbox CCI there, and of a vDSP leading to a switch that the
PBR links of its switch do not reach. If the guest unplugs a vUSP, the
vDSP above it is a Downstream Edge Port again.

The FM binds a vDSP and the Downstream ES VCS below it to the PIDs that
route between them (CXL r4.0 Section 7.7.12.3), with the PBR Switch
Command Set:

* Configure PID Binding binds a vDSP of a Host ES VCS, given by its VCS
  and vPPB, to a PID of a Fabric Port of the switch of the vUSP below
  it, and a Downstream ES VCS to a PID of the Host Edge Port of the
  VCS of the vDSP above it, with the latency and bandwidth of the path
  between them. Target vPPB is not used for a Downstream ES VCS, and the
  latency and bandwidth not for a Host ES VCS. QEMU builds the topology
  from the command line, so any other binding is Invalid Input, and so
  is Unbind, which the spec models as a hot-remove (CXL r4.0 Section
  7.7.12.6.2). Binding again replaces a binding.
* Get PID Binding returns a binding, FFFh as the PID until the FM binds
  it, with the latency and bandwidth of a Downstream ES VCS. Table 7-125
  of the spec says that Target vPPB is not used for a Host ES VCS, and
  Table 7-127, for Configure PID Binding, that it is not used for a
  Downstream ES VCS: QEMU follows Table 7-127 for both commands.

Both commands list the Background Operation effect in the Command
Effects Log, as the spec does, but complete at once. Identify Switch
Device counts a vDSP or a vUSP among the bound vPPBs once it is bound.
The host sees the vDSP and vUSP linked from the start, whether bound or
not, as QEMU does not route host traffic by PID.

The MCTP-based CCI of a PBR switch also has Get Virtual CXL Switch Info
(opcode 5200h, CXL r4.0 Section 7.6.7.2.1), which Section 7.6.7.2
requires of a switch with more than one VCS. Table 8-397 prohibits it
on a Switch Host Mailbox, so no Switch Mailbox CCI has it, whether
``x-mailbox-fmapi`` is set or not. It reports each VCS asked, with
min(vPPB List Limit, Number of vPPBs) of its vPPBs from Start vPPB on,
numbered as above:

* The upstream port of a Host ES VCS and the Downstream Edge Ports are
  bound to their physical ports, with Bound LD ID FFh.
* A vDSP and a vUSP are bound to the PID that Configure PID Binding
  gives them, and unbound until then, as Identify Switch Device counts
  them.
* The USP ID of a Host ES VCS is the physical port of its upstream
  port. The spec does not say which Fabric Port is that of a Downstream
  ES VCS: QEMU reports the one with the PID the vDSP above it is bound
  to, "the PID of the desired Downstream ES FPort" (CXL r4.0 Section
  7.7.12.3), and otherwise the lowest Fabric Port of the switch, or FFh
  if it has none.
* The number of entries does not depend on Start vPPB, so there may be
  entries past the last vPPB of a VCS, which the spec does not define:
  they are unbound, with no port and no LD.
* A VCS ID below 16, the Number of VCSs of Identify Switch Device, with
  no VCS is that of a disabled VCS, and any other ID is invalid.
* vPPB List Limit or Number of VCSs 0 is Invalid Input.
* A response holds the blocks that fit whole in the Response Message
  Limit of the CCI, from the first VCS ID of the request on, and its
  Number of VCSs says how many (CXL r4.0 Table 7-33). The spec does not
  say what of a request whose first block does not fit: it is Invalid
  Input.

Once a Downstream ES VCS is bound, the CDAT of its vUSP, which the host
reads over its DOE and the FM with Read CDAT, reports the latency of the
switch plus that of the path, and the lesser of their bandwidths (CXL
r4.0 Section 7.7.12.4.1), unless it is loaded from a file. QEMU takes a
latency or bandwidth of 0 in Configure PID Binding as no value given,
which changes nothing: the spec does not say. The CDAT Sequence is incremented when the
binding changes. Machine reset clears the bindings, and they are
migrated.

Fabric Crawl Out
~~~~~~~~~~~~~~~~
Fabric Crawl Out (opcode 5701h, CXL r4.0 Section 7.7.13.2) carries a
command to another PBR component of the fabric, a PBR switch or a GFD,
and returns its response.
It is one of the PBR Switch Command Set, so it is sent to the
MCTP-based CCI of a switch, or to its Switch Mailbox CCI with
``x-mailbox-fmapi=on``, from the primary FM. The command reaches the
MCTP-based CCI of the other switch, or the FM Interface of a GFD, which
processes it as one that arrived over a PBR link:

* By port (Target Type 0), the command goes out a Fabric Port of the
  switch, with DPID FFFh, to the switch at the other end of its link,
  whatever its PID, or out the DSP above a GFD to the GFD. This is how
  an FM reaches a PBR component it has not assigned a PID yet. A port
  the switch does not have is Invalid Input. So is an edge port: its
  far end is a host, or a device that is
  no PBR component, and the spec makes PBR components the only valid
  targets. The Tunnel Management Command does not reach the Type 3
  devices below the switch either, as described under PBR switch
  commands.
* By PID (Target Type 1), the switch routes the command with its DRTs:
  with the DRT of the port the command arrived on, which for the Switch
  Mailbox CCI is the upstream port, and DRT 0 for a Fabric Crawl Out on
  the Switch Mailbox CCI of a vUSP, which is no physical port, or on
  its MCTP-based CCI, which the switch processes itself, so that the
  command carried leaves from no port. A DRT entry gives an egress
  port, or an RGT entry, whose first egress port is used, as for static
  routing; dynamic routing is not modeled. Each switch the command
  reaches over a Fabric Port routes it on with the DRT of that port,
  unless it has the PID. The PID of the switch itself reaches its own
  MCTP-based CCI. A command routed out the DSP above a GFD reaches the
  GFD, which processes it if it has the PID, and otherwise drops it.
  The spec does not say which DRT routes a command leaving from the
  switch itself, nor which DRT a port uses, which is
  ``x-port-drt``.
* The switch that receives the command fails it with Invalid Input if
  the PID has no valid entry in its DRT, if the entry routes out an edge
  port, or for PID FFFh, which is reserved. A switch further on drops
  it, as PBR switches drop unroutable transactions, and so does a loop
  in the DRTs, once the command has crossed 32 links, and so does a GFD
  without the PID, even below the switch that received the command:
  Fabric Crawl Out then fails with Internal Error, as QEMU completes it
  at once. The trace events ``cxl_pbr_crawl_out_*`` follow the command
  from switch to
  switch.

The switch that the command reaches takes it to come from the FM that
sent the Fabric Crawl Out, the SPID of a request over a PBR link being
the PID of its sender. The spec does not say whether that is the PID of
the FM or of the forwarding switch: QEMU takes that of the FM. So an FM
claims the other switch with Claim Ownership crawled out, and that switch
accepts every command crawled out from its primary FM, but from any
other only the five commands that it accepts from any FM. Claiming a switch this way does not make
the FM the one using any of its CCIs.

A crawled-out command may itself be a Fabric Crawl Out, as to a device
with no PID beyond a switch reached by PID (CXL r4.0 Figure 7-56). A
request with more than two layers of tunnelling, Fabric Crawl Out or
Tunnel Management Command, is terminated with Unsupported (CXL r4.0
Section 7.7.13.2). This limits the Tunnel Management Command of any
switch too, which had no limit before: it reaches the LD of a Type 3
device below an HBR switch with two layers. No CCI that QEMU reaches through
two layers has the Tunnel Management Command, so in practice the limit
only terminates Fabric Crawl Out.

The response of the command crawled out must fit in that of Fabric
Crawl Out, with 16 bytes of headers. While the CCI that the command
reaches processes it, its response limit is what fits, as a power of 2,
but not below 256 bytes, the smallest limit; a response that still does
not fit fails Fabric Crawl Out with Internal Error. Through the 2048
bytes of the Switch Mailbox CCI, another switch has its full 1024, and a
switch beyond that 512. That limit is also what Identify reports there
as the Maximum Supported Message Size, and a command crawled out with a
longer payload is not processed: its response has Invalid Payload Length
(CXL r4.0 Table 8-216). The same applies to the Tunnel Management
Command.

The response is returned at once: the spec does not say how it is
routed back. No message crosses a link, and the switches that a command
crosses on its way are not otherwise involved.

G-FAM devices
~~~~~~~~~~~~~
A G-FAM device (GFD, CXL r4.0 Section 7.7.2) is a memory device of a
PBR fabric, shared by the hosts of the fabric, which reach it through
their GAEs. It is connected only to a downstream port of a PBR switch
(CXL r4.0 Section 7.7.5), over a PBR link of its own, a GFD link, and
has no PCIe function, so the host does not see it. A GFD is created
with cxl-gfd, which sits on no bus, and names its switch with
``pbr-switch``, which must come first on the command line, and the
physical port number of the downstream port above it with
``pbr-port``. ``sn`` is required, and is the serial number that its
Identify reports, with the PCIe IDs ``vid`` and ``did``, by default
19E5h and A129h, which are arbitrary, as it has no function. For
instance, two GFDs below ports 12 and 13 of pbr0 above, and one below
port 4 of pbr1, a switch reached over PBR links only::

  -device cxl-gfd,id=gfd0,pbr-switch=pbr0,pbr-port=12,sn=0x6000 \
  -device cxl-gfd,id=gfd1,pbr-switch=pbr0,pbr-port=13,sn=0x6001 \
  -device cxl-gfd,id=gfd2,pbr-switch=pbr1,pbr-port=4,sn=0x6002

The downstream port above a GFD shares the physical port numbers of its
switch with its other ports, and a number used twice is an error. It is
no PCI device, as no GFD link needs PCIe enumeration (CXL r4.0 Section
7.7.11.6), and it is a vPPB of no VCS. GFDs cannot be hotplugged. On the
switch:

* Identify Switch Device counts the port among the physical ports of the
  switch, but not among its vPPBs.
* Get Physical Port State reports it as a DSP, connected to a PBR
  component in PBR mode, PBR and 256B Flit capable, with its link up, in
  L0, at x16 and 64 GT/s, as for a Fabric Port.
* Physical Port Control does not control its PPB, which is not modeled:
  the port is Invalid Input.
* Get PID Target List does not list it. A GFD gets its PID when an FM
  claims it, and messages for it are routed with that PID. The spec
  names a downstream port connected to a GFD an Edge DSP, but gives it
  no PID that would ever be used.
* A DRT or RGT entry may route to it.
* Get PBR Link Partner Info reports what the GFD sends: Device Type 1,
  the PID of the GFD, or FFFh until an FM claims it, the first 16 bytes
  of its Identify response, and the UUIDs of the FMs registered with it.
  A GFD may have several ports and PIDs (CXL r4.0 Section 7.7.6.5), but
  QEMU models one of each: the far end port is reported as port 0, a
  number the spec does not give.

FMs reach the FM Interface of a GFD with Fabric Crawl Out, by port, or
by PID once they have claimed it and routed its PID, as described under
Fabric Crawl Out. Its Identify reports Component Type 04h, GFD, and its
maximum message payload is 1024 bytes. It carries the commands that
CXL r4.0 Table 8-215 requires on the FM Interface of a GFD: Identify,
Background Operation Status, Get and Set Response Message Limit, Get
Supported Logs, Get Log, the PBR Component Command Set, Get and Clear
Event Records, Get and Set MCTP Event Interrupt Policy, Identify Memory
Device, Get Health Info, Get and Set Alert Configuration, and the GFD
Component Management Command Set, described below, but for Get and Set
GDT Configuration (opcodes 4913h and 4914h), which are Unsupported. It
is gated as the CCIs of a switch are: until
an FM registers as primary FM with Claim Ownership, it accepts only the
five commands that a switch accepts from any FM. The PID and FM
registrations of a GFD are cleared on machine reset, with its response
message limit, and are in the migration stream of the cxl-gfd device.

Read CDAT on the FM Interface returns the CDAT of the GFD, which reports
its own characteristics (CXL r4.0 Section 7.7.12.4.2), whatever the
Target PID, which only a switch uses. It has a DSMAS for each Device
Media Partition (DMP), all Dynamic Capacity, with the media attributes
and at the base and length the DMP has, with the latency and bandwidth
DSLBIS entries of the memory of a Type 3 device. It is built again when
Set GFD DMP Configuration changes a DMP, with a new sequence number.

The memory of a GFD is Dynamic Capacity only (CXL r4.0 Section 7.7.2.3).
Its properties are:

* ``num-dmps``, 1 to 4, by default 2: its DMPs. Even DMPs are DRAM, odd
  ones persistent memory. DMP 0 is Sharable.
* ``dmp-size``, by default 4 GiB: the size of each DMP, a multiple of
  512 MiB, up to 1 PiB.
* ``dmp-block-size-mask``, by default 7C000000h, 64 MiB to 1 GiB: the
  block sizes that the DMPs support (Supported Block Size Mask of
  Identify GFD), which must include 256 MiB, bit 28.
* ``num-regions``, 1 to 8, by default 3: the DC Regions that hosts
  decode the memory of the GFD through.
* ``num-grpids``, 1 to 31, by default 31: its Memory Groups, the Number
  of Group IDs that Identify GFD reports. A SAT entry has 31 bits for
  the groups an RPID has access to.
* ``max-extents``, by default 64, and ``max-tags``, by default 16, 1 to
  1024: the extents and tags that it tracks.

After a reset, DMP i is at i times ``dmp-size``, with 256 MiB blocks.
Regions 0 and 1 are the halves of DMP 0; region 0 is all of DMP 0 if
there is only one region. Region k, from 2 on, is all of DMP k - 1, if
there is one; the other regions have no capacity. A region has the
memory attributes of the DMP it lies in: "On a GFD, DC Region block
size and memory attributes shall align with those of the DMP that
sources the media capacity" (CXL r4.0 Section 8.2.10.9.10.6). So
regions 0 and 1 are Sharable, and no region is read-only, although the
sharing example of CXL r4.0 Section 8.2.10.9.10.8 shares capacity
read-only through another Sharable region. No capacity is assigned, no
RPID has access to any group, and the QoS controls (CXL r4.0 Table
8-379), the MCTP Event Interrupt Policy and the Alert Configuration are
at their defaults. All of it is in the migration stream of the cxl-gfd
device.

Decode Lengths, and the capacities of Identify GFD, are in units of
256 MB, as the spec gives them; bases, lengths and block sizes are in
bytes. The GFD Component Management commands behave as follows where
the spec leaves room:

* Set GFD DMP Configuration checks each DMP against CXL r4.0 Section
  7.7.2.3, and that the DMPs do not overlap. The DMP Index of each entry
  must be that of its place in the list. A DMP with capacity assigned in
  its range, or in the range it would have, cannot change: Invalid
  Input. Regions that no longer lie in a DMP with their block size lose
  their capacity. Sanitize on Release of a DMP is ignored: it is a
  property of regions.
* Set GFD DC Region Configuration puts a region in one DMP, with its
  block size; regions do not overlap. A Decode Length and a Length of 0
  take the capacity of a region away. A region with capacity assigned
  in it cannot change: Invalid Input.
* GFD Dynamic Capacity Add makes an allocation, in one region, that
  Memory Groups access, with a tag of 16 bytes, or none if the tag is
  0s: capacity without a tag cannot be named by its tag. Capacity in a
  Sharable region must have a tag ("Within sharable regions ... this
  field is required", CXL r4.0 Table 8-230): Invalid Input, or an
  Invalid Extent List for the Prescriptive policy, otherwise. A tag names
  one allocation, and a tag in use is Invalid Input, or an Invalid
  Extent List for the Prescriptive policy, whose Region Number, Length
  and Tag are reserved: the capacity has the tag of its extents, which
  must all have the same, and lie in one region. The Shared Extent
  Sequence of an extent in a Sharable region is its place, in DPA
  order, among those of its allocation.
* Enable Shared Access lets another group access tagged capacity in a
  Sharable region, through a Sharable region, without moving it. The
  spec gives a block one Memory Group (CXL r4.0 Section 7.7.2.5), and
  does not say how sharing fits that.
* GFD Dynamic Capacity Release by tag, of the length of the capacity,
  takes it from the group; of less, of its last blocks in DPA order, if
  no other group accesses it; of more, Resources Exhausted. A
  Prescriptive release must name blocks that the group accesses, none
  of Sharable, tagged capacity. Capacity that no group accesses, and
  that the FM holds no reference on, is freed, with its tag. Sanitize
  on Release has nothing to do, as there is no data. A group with no
  capacity, and no RPID given access to it, is reclaimed: its
  Generation Number is 0 again.
* GFD Dynamic Capacity Add Reference and Remove Reference need a tag of
  capacity in a Sharable region; removing a reference that the FM does
  not hold does nothing.
* The list of Get GFD SAT Entry is at 06h: CXL r4.0 Table 8-375 puts it
  at 05h, inside Starting RPID Index. Set GFD SAT Entry checks every
  entry before setting any. Notify RPID is not kept: the GFD sends a
  GFD Async Message (GAM) to each RPID with it once the entries are
  set, as described under Global Memory Access Endpoints.
* The QoS controls and QoS Limit Fractions are kept, but no traffic is
  modeled: Get GFD QoS Status reports no backpressure.
* The event logs, which Identify Memory Device reports as one record
  long, are always empty. Set MCTP Event Interrupt Policy ignores the
  reserved bits, and returns the resulting settings, as CXL r4.0 Table
  8-236 defines an output payload. No Event Notification is ever sent.
* Lists are cut to what fits the response of the CCI.

A host reaches the Host Interface of a GFD (CXL r4.0 Section 7.7.2.5)
through its GAE, with Proxy GFD Management. The requests come from the
PID of the host's Host Edge Port, the Requester PID (RPID) of the host.
The Host Interface has, against Table 8-215, Identify, Background
Operation Status, Get Supported Logs, Get Log, Read CDAT, Identify
Memory Device, Identify GFD, Get GFD Status, Get GFD DC Region
Configuration, Get GFD DC Region Extent Lists, and Get and Set GDT
Configuration; Identify PBR Component, the FM commands, and anything
else are Unsupported. Get GFD
DC Region Extent Lists returns the extents of a Memory Group that the
SAT gives the RPID access to, and is otherwise Invalid Input. A host
configures the GFD Decoder Table (GDT) of its own RPID only, which the
spec leaves open: the RPID of Get and Set GDT Configuration must be
that of the request, or the command is Invalid Input. The GDT is a
property of the GFD:

* ``gdt-rpids``, 1 to 4095, by default 16: the RPIDs that may have
  valid GDT entries at once. Setting a valid entry for one more is
  Resources Exhausted; an RPID whose entries are all invalid frees its
  decoders.
* ``gdt-per-rpid``, 1 to 8, by default 8: the entries of each RPID,
  which Get GDT Configuration reports as GDT Total Entries. The spec
  allows up to 8 (CXL r4.0 Section 7.7.2.4). Setting entries past them
  is Resources Exhausted, as entries that "exceed the number of GDT
  decoders that are available to this host" are, and a GDT Start Index
  past them is Invalid Input.

Set GDT Configuration checks every entry before it sets any. Each entry
must have the GDT Index of its place in the list; a valid entry must
have an Interleave Ways of 0 to 8 and an Interleave Granularity of 0 to
6 (CXL r4.0 Table 7-84), a Way within the set, and a nonzero length,
lie in one DC region, with Starting DPA, Length, and Starting HPA
aligned to the block size of the region, and overlap no other valid
entry of the RPID. Any of these is Invalid Input. Coh on a region
without hardware coherency, which no region of a GFD has, is
Unsupported. Reserved fields are not kept, nor the fields of an entry
that is not valid. Get GDT Configuration with a GDT Count of 0 returns
only the totals; otherwise it returns the entries that exist from GDT
Start Index, which must be one of them. No access to the memory of the
GFD decodes through the GDT, as hosts do not access it.

The GDT is reset with the machine, and is migrated.

Global Memory Access Endpoints
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
A host manages its access to G-FAM through the Global Memory Access
Endpoint (GAE) of its VCS (CXL r4.0 Section 7.7.2.6), a Mailbox CCI
presented to the host as a PCIe endpoint in the upstream port of the
VCS: a Switch Mailbox CCI function with ``gae=on``. Its switch must
have ``gaes=on``, which says that it supports GAEs, and gives its
MCTP-based CCI the GAE Management Command Set, which the FM uses. For
instance, for pbr0 above::

  -device cxl-pbr-switch,id=pbr0,sn=0x5000,gaes=on \
  ...
  -device cxl-switch-mailbox-cci,bus=root_port0,addr=0.1,target=us0,gae=on

The GAE of a Downstream ES VCS, in its vUSP, which configures the FAST
and LDST of its Edge DSPs, is not modeled: ``gae=on`` on a function
whose target is a vUSP fails to realize, as it does on a switch without
``gaes=on`` and on an HBR switch. The resources of the GAE are
properties of the function:

* ``gae-threads``, 1 to 256, by default 4: its proxy threads, each of
  which may have one Proxy GFD Management request outstanding.
* ``x-gae-proxy-delay-ms``, for testing, by default 3000: how long a
  proxied request takes, as described below.
* ``gae-max-pids``, 1 to 4095, by default 64: the PIDs that the FM may
  enable at once in the GFD Mapping Vector (GMV) and VendPrefixL0
  Target Vector (VTV).
* ``gae-fast-segments``, a power of 2 up to 16384, by default 16, and
  ``gae-idt-entries``, 1 to 16384, by default 64: the entries of the
  FAST and IDT of the upstream port. The spec recommends 4K to 16K
  (CXL r4.0 Section 7.7.2.4); smaller tables are read in one response,
  and nothing decodes addresses through them.
* ``x-gae-gam-entries``, for testing, 2 to 256, by default 256: the
  entries of the GAM Buffer, whose size the spec does not give. Its
  8-bit Head and Tail Index address 256. 128 entries fill one 4 KiB
  page.

The FM sees the GAE in the GAE Support Map of Identify PBR Switch, and
in the GAE Support bit of the upstream port in Get Physical Port State,
bit 4 of its Current Port Configuration State. On the MCTP-based CCI of
a switch with ``gaes=on``, and, with ``x-mailbox-fmapi=on``, on its
Switch Mailbox CCIs, against CXL r4.0 Table 8-397, the FM has the GAE
Management Command Set (opcodes 59xxh, Section 7.7.15):

* Identify VCS GAE reports the GAE of a VCS as Identify GAE does to the
  host.
* Get VCS PID Access Vectors reads the GMV and VTV.
* Configure VCS PID Access enables and disables PIDs in them, and keeps
  the latency and bandwidth of the path to each PID enabled in either.
  Enabling more PIDs than ``gae-max-pids`` is Invalid Input, a code
  the spec does not give, as are PID FFFh, a reserved operation, and
  Update Latency/BW for a PID that is not enabled. The change
  notification that the GAE sends the host is not defined, and not
  modeled.
* Get and Set VendPrefixL0 State keep the VendPrefixL0 setting of the
  VCS. Reserved bits are ignored, and what the FM disables the host
  loses. A switch has them with ``gaes=on``, which the spec takes to
  mean that it supports VendPrefixL0 (CXL r4.0 Section 7.7.15.5), but
  no VendPrefixL0 TLP prefix is modeled: the setting is only kept and
  reported.

A VCS that does not exist, or has no GAE, is Invalid Input.

On the Switch Mailbox CCI of the GAE, the host has Get and Set GAM
Buffer and the GAE Command Set (opcodes 58xxh, Section 7.7.14):

* Identify GAE reports ``gae-max-pids``, the VendPrefixL0 support that
  the FM allows, that the GIM bit of FAST entries is configurable, the
  threads and how many are free, and, for vPPB 0, the upstream port,
  ``gae-fast-segments`` segments. The downstream ports report none, as
  their peer FASTs are not modeled.
* Get PID Access Vectors reads the GMV and VTV, with Number of Bytes at
  4h: CXL r4.0 Table 7-164 prints 1h, inside Start Byte.
* Get PID Interrupt Vector reads the PIDs that GAMs came from. Clear on
  Read clears the whole vector, as Table 7-161 says, not just the bytes
  read. As "no interrupts" may be "lost" between the read and the clear,
  Clear on Read of more bytes than the response can hold is Invalid
  Input, and clears nothing. The spec names no error for a range past
  the end of the vector: Invalid Input, as for Get PID Access Vectors.
* Get FAST/IDT Capabilities reports, for vPPB 0, the FAST and IDT as
  the host configured them, and the PIDs of the Host Edge Port; for a
  downstream port, no FAST or IDT, and the PID of its Downstream Edge
  Port, or none for a vDSP.
* Set FAST/IDT Configuration configures vPPB 0 only. FabricBase and
  FabricLimit are aligned to the segment size, Limit above Base, unless
  either is 0, which disables the FAST, and the FAST has a segment for
  each segment between them. The spec has the FAST hit "between
  FabricBase and FabricLimit inclusive" (Section 7.7.2.4), but its
  example, and the alignment of Limit, make Limit the end of the range:
  QEMU takes it to be exclusive. The host may enable VendPrefixL0 only
  as far as the FM allows it.
* Set FAST Segment Entries checks that Interleave Mode and Granularity
  are not reserved, that a direct segment names a PID enabled in the
  GMV, or in the VTV for a GIM segment, and that an interleaved one
  names an interleave set that lies in the IDT. Set IDT DPID Entries
  checks that each DPID is enabled in the GMV or the VTV, which the
  spec does not say. A PID that the FM disables later stays in the
  tables. Both check every entry before they set any, and do not keep
  reserved fields, or the fields of an entry that is not valid.
* Get FAST Segment Entries and Get IDT DPID Entries return as many
  entries as fit the response, and say how many.
* Set GAM Buffer starts a buffer that becomes valid, or valid at another
  address, empty, with Head at Tail; the spec does not say. Otherwise it
  moves Tail. A Tail Index past the end of the buffer is Invalid Input.
  Valid 0 stops logging. Clear Overflow clears Buffer Overflow.
* Proxy GFD Management, Get Proxy Thread Status and Cancel Proxy
  Thread are described below.

A count of 0, entries past the end of a table, a vPPB that does not
exist or has no FAST, and anything else the spec does not allow are
Invalid Input.

The commands of the GAE come from the host, not from an FM, so the
restriction of the switch to its primary FM (CXL r4.0 Section
7.7.12.2) does not apply to them: when an FM claims the switch through
another mailbox, the host keeps using its GAE, and the Command Effects
Log of the mailbox of the GAE lists the commands of the GAE with the
five commands that any FM may send. Every other command, the GAE
Management Command Set included, stays gated there.

Proxy GFD Management (CXL r4.0 Section 7.7.14.10) is asynchronous. The
GAE checks the request, takes a thread for it, and returns at once the
Command Sequence Number (CSN) of the thread, which counts the requests
to the PID, and the threads left free. The thread is In Progress until
``x-gae-proxy-delay-ms`` later, on the virtual clock, when the GAE
reads the request from host memory with DMA, sends it to the GFD, and
writes the response to host memory, after which the thread is free. Get
Proxy Thread Status reports whether the thread of a PID and CSN is In
Progress, and Cancel Proxy Thread frees it, with nothing written; a
thread that is not In Progress is not an error for either. The command
is refused with:

* Invalid Input, as the spec says, for a PID that the GMV does not
  enable, or that already has a request outstanding; and, where the
  spec says nothing, for a Request Size below 12 bytes, the CCI message
  header, or above 1024 bytes, header included (CXL r4.0 Section
  3.1.11.1), a Maximum Response Size below 12 bytes, and a Host Edge
  Port with no PID, which no request can come from.
* Resources Exhausted, with no thread free.

The request goes, as a GFD Management VDM would, from the Host Edge
Port, by the DRTs of the switches, to the Host Interface of the GFD. If
the GMV no longer enables the PID when the request is due, the GAE
does not pull it (CXL r4.0 Section 3.1.11.1), and the GFD never sees
it; if no DRT routes it to a GFD that has the PID, it is dropped. In
either case nothing is written, and the thread stays In Progress until
the host cancels it, as with a GFD that does not respond. The GMV is
checked again before the response is written, as the spec has it, but
the GFD processes the request at once, so nothing can disable the PID
in between. The response is written whole, the CCI message header and
the payload. It is 1024 bytes at most, header included, as the SeqLen
of DCReq-Last bounds it (CXL r4.0 Section 3.1.11.4), so the GFD
answers with no more than 512 bytes of payload. A response larger than
Maximum Response Size, or than that, is written as a header alone,
with Internal Error, which the spec does not give; when the request
cannot be read from host memory, nothing is written and the thread is
freed.

A GFD sends a GAM (CXL r4.0 Section 3.1.11.6) to each RPID that Set GFD
SAT Entry sets with Notify RPID, with GFD Extent List Change, 0Ah, as
its notification (Table 8-239). The GAM goes, by the DRTs, from the
downstream port above the GFD to an Edge Port that has the RPID; it is
delivered to the GAE of the VCS of a Host Edge Port that has it.
Otherwise it is dropped: a GAM is not sent to peer devices, through a
Downstream Edge Port, nor to a VCS without a GAE, a PBR switch, or a
GFD (Section 7.7.2.7). On receipt, whatever the GMV says, the GAE sets
the bit of the GFD in the PID Interrupt Vector, and, if the GAM Buffer
is valid, writes the GAM at Head Index and moves Head on. A full buffer,
with Head just before Tail, keeps its entries and sets Buffer Overflow.
The GAM has a Timestamp of 0, as the GFD keeps no time, and no
interrupt is sent: the host polls Get GAM Buffer or Get PID Interrupt
Vector. A GAM that cannot be written to host memory is lost, and Head
does not move.

The state of the GAE belongs to the switch: it is cleared when the
machine is reset, requests outstanding included, which are not
completed, and it is in the migration stream of the function. A request
outstanding is migrated with the time it is due. The rest of the
function, its PCI configuration and its mailbox, is not migrated, as it
was not before: after a migration, the guest finds the function
unconfigured, and a request outstanding, or a GAM, that is due then
cannot be read or written in host memory, as the function no longer
masters the bus.

Not modeled yet:

* The memory of GFDs as hosts access it; routing by the RGTs, and
  dynamic routing. The DRTs route Fabric Crawl Out, proxied requests
  and GAMs only.
* The GAE of a Downstream ES VCS, and the change notification of
  Configure VCS PID Access.
* Link Partner Info messages and the events of links going up or down.
* The Hot Reset of a vDSP and a vUSP when they are bound (CXL r4.0
  Section 7.7.11.3.4), unbinding them, and VCSs added at runtime.
* Bind vPPB, Unbind vPPB and Generate AER Event, the optional commands
  of the Virtual Switch Command Set.

Deprecations
------------

The Type 3 device [memdev] attribute has been deprecated in favor of the
[persistent-memdev] attributes. [memdev] will default to a persistent memory
device for backward compatibility and is incapable of being used in combination
with [persistent-memdev].

Kernel Configuration Options
----------------------------

In Linux 5.18 the following options are necessary to make use of
OS management of CXL memory devices as described here.

* CONFIG_CXL_BUS
* CONFIG_CXL_PCI
* CONFIG_CXL_ACPI
* CONFIG_CXL_PMEM
* CONFIG_CXL_MEM
* CONFIG_CXL_PORT
* CONFIG_CXL_REGION

References
----------

 - Consortium website for specifications etc:
   http://www.computeexpresslink.org
 - Compute Express Link (CXL) Specification, Revision 3.1, August 2023
