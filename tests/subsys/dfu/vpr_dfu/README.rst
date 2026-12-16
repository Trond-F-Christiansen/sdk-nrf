VPR DFU loader test
###################

Tests the ``DFU_TARGET_VPR`` target (:file:`subsys/dfu/dfu_target/src/dfu_target_vpr.c`) for PPR and
FLPR firmware updates on the nRF9251 DK.

The application core downloads signed coprocessor images through the ``dfu_target`` API into the
staging partitions, installs them into the coprocessor code partitions, and reads the version and a
heartbeat counter that the coprocessor firmware publishes in its IPC shared memory.

Test images
***********

:file:`fw` is a small firmware for ``cpuppr`` and ``cpuflpr``. :file:`build_images.py` builds it as
version 1 and 2 for both cores, packs the binaries into VPR images with
:file:`subsys/dfu/dfu_target/vpr_image.py`, signs them with the throwaway key in :file:`keys`
(not for production use) and writes a corrupted copy of the PPR version 2 image.
A VPR image is a 32-byte header (magic ``VPRI``, core, size, version), the binary and a TLV block
with a SHA-256 hash and an ECDSA P-256 signature.

.. code-block:: console

   python3 build_images.py --mode ram --out <images>   # RAM-loaded (copied to TCM)
   python3 build_images.py --mode xip --out <images>   # executes in place from MRAM

Building and running
********************

.. code-block:: console

   export VPR_TEST_IMAGES_DIR=<images>
   west build -b nrf9251dk@0.5.0/nrf9251/cpuapp --sysbuild -d <build> app
   # XIP: add  -- -Dapp_EXTRA_DTC_OVERLAY_FILE=<abs path>/app/xip.overlay
   # Modem: add -- -Dapp_EXTRA_CONF_FILE=<abs path>/app/modem.conf
   west flash -d <build>

The results are printed on the first VCOM port. The interrupted install test reboots the DK;
the test suite runs again and checks that the install was completed during boot.

Test cases
**********

* PPR and FLPR: install version 1, update to version 2, and check that the new image runs.
* A corrupted and a truncated image are rejected and the running image is kept.
* The image type and the core are identified from the first 32 bytes, as ``fota_download`` does.
* An image built for the other core is rejected.
* With the modem library enabled: the install stops and restarts the modem (``AT+CGMR`` is
  answered before and after).
* An install that is interrupted halfway is completed after a reboot.
* An update that is scheduled with ``dfu_target_schedule_update()`` is installed at the next boot.
* An experiment (modem build only) that writes to MRAM10 while the modem is active and reports
  the number of errors. It does not fail the test.

The test does not download over the network. ``fota_download`` is covered only by the build
(``DFU_TARGET_VPR`` with ``FOTA_DOWNLOAD``).
