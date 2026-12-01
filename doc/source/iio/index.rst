Linux Industrial I/O Subsystem
==============================

.. image:: /_static/iio_logo.png
   :align: right

The Industrial I/O subsystem supports devices that are, in some sense, analog
to digital or digital to analog converters: ADCs, DACs, accelerometers, gyros,
IMUs, capacitance to digital converters, pressure, light, proximity and
temperature sensors, magnetometers, DDS, PLLs and variable/programmable gain
amplifiers.

It fills the gap between hwmon, aimed at low sample rate sensors such as fan
speed control and temperature measurement, and input, aimed at human interaction
devices such as keyboards, mice, touch screens and joysticks. In some cases
there is considerable overlap between these and IIO.

A typical IIO device is connected via SPI or I2C. DMA operated devices, such as
those connected to a high speed synchronous serial or parallel interface or to
FPGA peripherals, are also supported. Unlike SPI or I2C, these are not
abstracted by Linux bus drivers, so they depend on the processor platform.

The kernel-side documentation is available in the
:external+kernel:doc:`Linux kernel documentation <driver-api/iio/index>`.
This page covers what is specific to Analog Devices devices. For the user space
side, see :doc:`/theory` and :doc:`/usage`.

Overview
--------

.. image:: iio_block_view.png
   :width: 500px

The subsystem provides:

- Device registration and handling.
- Polled access to device channels via sysfs.
- Event chrdevs, a route to user space for hardware triggered events such as
  threshold or free-fall detection. An event carries only an event code and a
  timestamp, any associated data must be read by polling. Events are enabled
  and disabled via sysfs.
- Hardware ring buffers, found on some sensors, which reduce the load on the
  host CPU by buffering samples based on an internal sampling clock. Each has
  an event chrdev, for example to signal that the buffer is 50% full, and an
  access chrdev to read back the raw data.
- Triggers and software ring buffers (IIO lock free ring or kfifo).

Triggers
~~~~~~~~

Data capture can be started by an external signal (trigger), such as a data
ready signal, a GPIO line, a periodic interrupt or a user space read of a sysfs
file. One trigger can start the capture of several sensors, and a trigger can be
unrelated to the sensor itself. Triggers fill the software ring buffers the
same way hardware buffers are filled. See :doc:`/usage` for how libiio assigns
triggers.

.. toctree::
   :hidden:

   iio-trig-sysfs
   iio-trig-bfin-timer

.. list-table::
   :header-rows: 1

   - - name
     - description
   - - iio-trig-gpio
     - Provides support for using GPIO pins as IIO triggers.
   - - iio-trig-rtc
     - Provides support for using periodic capable real time clocks as IIO
       triggers.
   - - :doc:`iio-trig-sysfs`
     - Provides support for using SYSFS entry as IIO triggers.
   - - :doc:`iio-trig-bfin-timer`
     - Provides support for using a Blackfin timer as IIO triggers.

Ring buffer
~~~~~~~~~~~

.. image:: ringbuffer.png
   :align: left
   :width: 400px

A ring buffer, or circular buffer, is a fixed-size buffer used as if it were
connected end-to-end, which makes it well suited to producer-consumer data
streams. A producer such as an ADC may be allowed to overwrite old data if the
consumer, such as a user space application, momentarily cannot keep up, but the
buffer is normally sized so that this never happens.

.. clear-content::

Pointers
--------

- IIO mailing list: linux-iio@vger.kernel.org
- `IIO ABI documentation <https://www.kernel.org/doc/Documentation/ABI/testing/sysfs-bus-iio>`__
- `IIO Oscilloscope <https://github.com/analogdevicesinc/iio-oscilloscope>`__
- `IIO High Speed <https://events.static.linuxfound.org/sites/events/files/slides/iio_high_speed.pdf>`__
- `Software Defined Radio using the IIO framework <https://video.fosdem.org/2015/devroom-software_defined_radio/iiosdr.mp4>`__
- `LibIIO - A Library for Interfacing with Linux IIO Devices - Dan Nechita, Analog Devices Inc <https://www.youtube.com/watch?v=p_VntEwUe24>`__
