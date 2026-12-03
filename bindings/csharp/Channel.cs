// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2014-2026 Analog Devices, Inc.
 * Author: Paul Cercueil <paul.cercueil@analog.com>
 */

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;

namespace iio
{
    /// <summary><see cref="iio.Channel"/> class:
    /// Contains the representation of an input or output channel.</summary>
    public class Channel
    {
        /// <summary><see cref="iio.Channel.ChannelModifier"/> class:
        /// Contains the available channel modifiers.</summary>
        public enum ChannelModifier
        {
            IIO_NO_MOD,
            IIO_MOD_X,
            IIO_MOD_Y,
            IIO_MOD_Z,
            IIO_MOD_X_AND_Y,
            IIO_MOD_X_AND_Z,
            IIO_MOD_Y_AND_Z,
            IIO_MOD_X_AND_Y_AND_Z,
            IIO_MOD_X_OR_Y,
            IIO_MOD_X_OR_Z,
            IIO_MOD_Y_OR_Z,
            IIO_MOD_X_OR_Y_OR_Z,
            IIO_MOD_LIGHT_BOTH,
            IIO_MOD_LIGHT_IR,
            IIO_MOD_ROOT_SUM_SQUARED_X_Y,
            IIO_MOD_SUM_SQUARED_X_Y_Z,
            IIO_MOD_LIGHT_CLEAR,
            IIO_MOD_LIGHT_RED,
            IIO_MOD_LIGHT_GREEN,
            IIO_MOD_LIGHT_BLUE,
            IIO_MOD_QUATERNION,
            IIO_MOD_TEMP_AMBIENT,
            IIO_MOD_TEMP_OBJECT,
            IIO_MOD_NORTH_MAGN,
            IIO_MOD_NORTH_TRUE,
            IIO_MOD_NORTH_MAGN_TILT_COMP,
            IIO_MOD_NORTH_TRUE_TILT_COMP,
            IIO_MOD_RUNNING,
            IIO_MOD_JOGGING,
            IIO_MOD_WALKING,
            IIO_MOD_STILL,
            IIO_MOD_ROOT_SUM_SQUARED_X_Y_Z,
            IIO_MOD_I,
            IIO_MOD_Q,
            IIO_MOD_CO2,
            IIO_MOD_VOC,
            IIO_MOD_LIGHT_UV,
            IIO_MOD_LIGHT_DUV,
            IIO_MOD_PM1,
            IIO_MOD_PM2P5,
            IIO_MOD_PM4,
            IIO_MOD_PM10,
            IIO_MOD_ETHANOL,
            IIO_MOD_H2,
            IIO_MOD_O2,
            IIO_MOD_LINEAR_X,
            IIO_MOD_LINEAR_Y,
            IIO_MOD_LINEAR_Z,
            IIO_MOD_PITCH,
            IIO_MOD_YAW,
            IIO_MOD_ROLL,
            IIO_MOD_LIGHT_UVA,
            IIO_MOD_LIGHT_UVB,
            IIO_MOD_RMS,
            IIO_MOD_ACTIVE,
            IIO_MOD_REACTIVE,
            IIO_MOD_APPARENT,
            IIO_MOD_QUATERNION_AXIS
        }

        /// <summary><see cref="iio.Channel.ChannelType"/> class:
        /// Contains the available channel types.</summary>
        public enum ChannelType
        {
            IIO_VOLTAGE,
            IIO_CURRENT,
            IIO_POWER,
            IIO_ACCEL,
            IIO_ANGL_VEL,
            IIO_MAGN,
            IIO_LIGHT,
            IIO_INTENSITY,
            IIO_PROXIMITY,
            IIO_TEMP,
            IIO_INCLI,
            IIO_ROT,
            IIO_ANGL,
            IIO_TIMESTAMP,
            IIO_CAPACITANCE,
            IIO_ALTVOLTAGE,
            IIO_CCT,
            IIO_PRESSURE,
            IIO_HUMIDITYRELATIVE,
            IIO_ACTIVITY,
            IIO_STEPS,
            IIO_ENERGY,
            IIO_DISTANCE,
            IIO_VELOCITY,
            IIO_CONCENTRATION,
            IIO_RESISTANCE,
            IIO_PH,
            IIO_UVINDEX,
            IIO_ELECTRICALCONDUCTIVITY,
            IIO_COUNT,
            IIO_INDEX,
            IIO_GRAVITY,
            IIO_POSITIONRELATIVE,
            IIO_PHASE,
            IIO_MASSCONCENTRATION,
            IIO_DELTA_ANGL,
            IIO_DELTA_VELOCITY,
            IIO_COLORTEMP,
            IIO_CHROMATICITY,
            IIO_ATTENTION,
            IIO_ALTCURRENT,
            IIO_COVERAGE,
            IIO_VOLUMEFLOW,
            IIO_FREQUENCY,
            IIO_CHAN_TYPE_UNKNOWN = Int32.MaxValue
        }

        public struct DataFormat
        {
            /// <summary>Total length of the sample, in bits</summary>
            public uint length;

            /// <summary>Length of valuable data in the sample, in bits</summary>
            public uint bits;

            /// <summary>Right-shift to apply when converting sample</summary>
            public uint shift;

            /// <summary>True if the sample is signed</summary>
            [MarshalAs(UnmanagedType.I1)] public bool is_signed;

            /// <summary>True if the sample if fully defined, sign-extended, etc.</summary>
            [MarshalAs(UnmanagedType.I1)] public bool is_fully_defined;

            /// <summary>True if the sample is in big-endian format</summary>
            [MarshalAs(UnmanagedType.I1)] public bool is_be;

            /// <summary>True if the sample should be scaled when converted</summary>
            [MarshalAs(UnmanagedType.I1)] public bool with_scale;

            /// <summary>Scale to apply if with_scale is True</summary>
            public double scale;

            /// <summary>Number of times length repeats</summary>
            public uint repeat;

            /// <summary>Contains a value to be added to the raw sample before applying the scale.</summary>
            public double offset;

            /// <summary>True if the sample is a floating-point number</summary>
            [MarshalAs(UnmanagedType.I1)] public bool is_float;
        }

        internal IntPtr chn;
        public readonly Device dev;

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_id(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_name(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_label(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_parent(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern uint iio_channel_get_attrs_count(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern uint iio_channel_get_event_attrs_count(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_attr(IntPtr chn, uint index);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_event_attr(IntPtr chn, uint index);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        private static extern bool iio_channel_is_output(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        private static extern bool iio_channel_is_scan_element(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern void iio_channel_enable(IntPtr chn, IntPtr mask);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern void iio_channel_disable(IntPtr chn, IntPtr mask);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        private static extern bool iio_channel_is_enabled(IntPtr chn, IntPtr mask);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern uint iio_channel_read(IntPtr chn,
				IntPtr block, IntPtr dst, uint len,
				[MarshalAs(UnmanagedType.I1)] bool raw);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern uint iio_channel_write(IntPtr chn,
				IntPtr block, IntPtr src, uint len,
				[MarshalAs(UnmanagedType.I1)] bool raw);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern IntPtr iio_channel_get_data_format(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern int iio_channel_refresh_format(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern long iio_channel_get_index(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern int iio_channel_get_modifier(IntPtr chn);

        [DllImport(IioLib.dllname, CallingConvention = CallingConvention.Cdecl)]
        private static extern int iio_channel_get_type(IntPtr chn);

        /// <summary>The name of this channel.</summary>
        public readonly string name;

        /// <summary>The label of this channel.</summary>
        public string label { get; private set; }

        /// <summary>The parent channel of this channel, belonging to the same device.</summary>
        /// <remarks>Channels can be organized in a tree-like structure, for instance
        /// to group the subchannels configuring a primary output channel.
        /// <c>null</c> if the channel has no parent.</remarks>
        public Channel parent
        {
            get
            {
                IntPtr parent_ptr = iio_channel_get_parent(chn);

                if (parent_ptr == IntPtr.Zero)
                    return null;

                foreach (Channel c in dev.channels)
                {
                    if (c.chn == parent_ptr)
                        return c;
                }

                return new Channel(dev, parent_ptr);
            }
        }

        /// <summary>An identifier of this channel.</summary>
        /// <remarks>It is possible that two channels have the same ID,
        /// if one is an input channel and the other is an output channel.</remarks>
        public readonly string id;

        /// <summary>Get the index of this channel.</summary>
        public readonly uint index;

        /// <summary>Contains <c>true</c> if the channel is an output channel,
        /// <c>false</c> otherwise.</summary>
        public readonly bool output;

        /// <summary>Contains <c>true</c> if the channel is a scan element,
        /// <c>false</c> otherwise.</summary>
        /// <remarks>If a channel is a scan element, then it is possible to enable it
        /// and use it for I/O operations.</remarks>
        public readonly bool scan_element;

        /// <summary>A <c>Dictionary</c> of all the attributes that this channel has. Key is the attribute name.</summary>
        public readonly IReadOnlyDictionary<string, Attr> attrs;

        /// <summary>A <c>Dictionary</c> of all the event attributes that this channel has. Key is the attribute name.</summary>
        public readonly IReadOnlyDictionary<string, Attr> event_attrs;

        /// <summary>The modifier of this channel.</summary>
        public ChannelModifier modifier { get; private set; }

        /// <summary>The type of this channel.</summary>
        public ChannelType type { get; private set; }

        /// <summary>Represents the format of a data sample.</summary>
        public DataFormat format { get; private set; }

        internal Channel(Device dev, IntPtr chn)
        {
            if (chn == IntPtr.Zero)
                throw new IIOException("Channel pointer is null");

            IntPtr fmt_struct = iio_channel_get_data_format(chn);
            if (fmt_struct == IntPtr.Zero)
                throw new IIOException("Unable to get data format for channel");

            uint nb_attrs = iio_channel_get_attrs_count(chn);
            uint nb_event_attrs = iio_channel_get_event_attrs_count(chn);

            this.dev = dev;
            this.chn = chn;
            modifier = (ChannelModifier) iio_channel_get_modifier(chn);
            type = (ChannelType) iio_channel_get_type(chn);
            format = (DataFormat)Marshal.PtrToStructure(fmt_struct, typeof(DataFormat));

            var attrsDict = new Dictionary<string, Attr>();
            for (uint i = 0; i < nb_attrs; i++)
            {
                IntPtr attr_ptr = iio_channel_get_attr(chn, i);
                if (attr_ptr == IntPtr.Zero)
                    throw new IIOException("Unable to get channel attribute at index " + i);
                Attr a = new Attr(attr_ptr);
                attrsDict[a.name] = a;
            }
            attrs = attrsDict;

            var eventAttrsDict = new Dictionary<string, Attr>();
            for (uint i = 0; i < nb_event_attrs; i++)
            {
                IntPtr attr_ptr = iio_channel_get_event_attr(chn, i);
                if (attr_ptr == IntPtr.Zero)
                    throw new IIOException("Unable to get channel event attribute at index " + i);
                Attr a = new Attr(attr_ptr);
                eventAttrsDict[a.name] = a;
            }
            event_attrs = eventAttrsDict;

            IntPtr name_ptr = iio_channel_get_name(this.chn);
            if (name_ptr == IntPtr.Zero)
            {
               name = "";
            }
            else
            {
                name = UTF8Marshaler.PtrToStringUTF8(name_ptr);
            }

            IntPtr label_ptr = iio_channel_get_label(this.chn);
            label = label_ptr == IntPtr.Zero ? "" : UTF8Marshaler.PtrToStringUTF8(label_ptr);

            IntPtr id_ptr = iio_channel_get_id(this.chn);
            if (id_ptr == IntPtr.Zero)
                throw new IIOException("Unable to get channel ID");
            id = Marshal.PtrToStringAnsi(id_ptr);

            output = iio_channel_is_output(this.chn);
            scan_element = iio_channel_is_scan_element(this.chn);
            index = (uint) iio_channel_get_index(this.chn);
        }

        /// <summary>Enable the current channel, so that it can be used for I/O operations.</summary>
        public void enable(ChannelsMask mask)
        {
            if (mask == null)
                throw new ArgumentNullException("mask");

            iio_channel_enable(this.chn, mask.hdl);
        }

        /// <summary>Disable the current channel.</summary>
        public void disable(ChannelsMask mask)
        {
            if (mask == null)
                throw new ArgumentNullException("mask");

            iio_channel_disable(this.chn, mask.hdl);
        }

        /// <summary>Returns whether or not the channel has been enabled.</summary>
        public bool is_enabled(ChannelsMask mask)
        {
            if (mask == null)
                throw new ArgumentNullException("mask");

            return iio_channel_is_enabled(this.chn, mask.hdl);
        }

        /// <summary>Extract the samples corresponding to this channel from the
        /// given <see cref="iio.Block"/> object.</summary>
        /// <param name="block">A valid instance of the <see cref="iio.Block"/> class.</param>
        /// <param name="raw">If set to <c>true</c>, the samples are not converted from their
        /// hardware format to their host format.</param>
        /// <returns>A <c>byte</c> array containing the extracted samples.</returns>
        /// <exception cref="IioLib.IIOException">The samples could not be read.</exception>
        public byte[] read(Block block, bool raw = false)
        {
            if (block == null)
                throw new ArgumentNullException("block");

            if (this.output)
                throw new IIOException("Unable to read from output channel");

            byte[] array = new byte[block.size];
            MemoryStream stream = new MemoryStream(array, true);
            GCHandle handle = GCHandle.Alloc(array, GCHandleType.Pinned);
            IntPtr addr = handle.AddrOfPinnedObject();
            uint count;

            count = iio_channel_read(this.chn, block.hdl, addr, block.size, raw);
            handle.Free();
            stream.SetLength((long) count);
            return stream.ToArray();

        }

        /// <summary>
        /// Write the specified array of samples corresponding to this channel into the
        /// given <see cref="iio.Block"/> object.</summary>
        /// <param name="block">A valid instance of the <see cref="iio.Block"/> class.</param>
        /// <param name="array">A <c>byte</c> array containing the samples to write.</param>
        /// <param name="raw">If set to <c>true</c>, the samples are not converted from their
        /// host format to their native format.</param>
        /// <returns>The number of bytes written.</returns>
        /// <exception cref="IioLib.IIOException">The samples could not be written.</exception>
        public uint write(Block block, byte[] array, bool raw = false)
        {
            if (block == null)
                throw new ArgumentNullException("block");
            if (array == null)
                throw new ArgumentNullException("array");

            if (!this.output)
                throw new IIOException("Unable to write to an input channel");

            GCHandle handle = GCHandle.Alloc(array, GCHandleType.Pinned);
            IntPtr addr = handle.AddrOfPinnedObject();
            uint count;

            count = iio_channel_write(this.chn, block.hdl, addr,
                        (uint) array.Length, raw);
            handle.Free();

            return count;
        }

        /// <summary>
        /// Refresh the channel's data format from the hardware.
        /// Call this after changing any attribute that affects channel format
        /// (e.g., oversampling_ratio) and before opening a buffer.</summary>
        /// <exception cref="IioLib.IIOException">The format could not be refreshed.</exception>
        public void refresh_format()
        {
            int ret = iio_channel_refresh_format(this.chn);
            if (ret < 0)
                throw new IIOException("Unable to refresh channel format", ret);

            // Update the cached format after successful refresh
            IntPtr fmt_struct = iio_channel_get_data_format(this.chn);
            format = (DataFormat)Marshal.PtrToStructure(fmt_struct, typeof(DataFormat));
        }
    }
}
