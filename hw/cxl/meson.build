system_ss.add(when: 'CONFIG_CXL',
               if_true: files(
                   'cxl-component-utils.c',
                   'cxl-device-utils.c',
                   'cxl-mailbox-utils.c',
                   'cxl-host.c',
                   'cxl-cdat.c',
                   'cxl-events.c',
                   'cxl-pbr.c',
                   'cxl-pbr-switch.c',
                   'cxl-pbr-link.c',
                   'cxl-gfd.c',
                   'switch-mailbox-cci.c',
               ))
stub_ss.add(files(
                   'cxl-host-stubs.c',
               ))
