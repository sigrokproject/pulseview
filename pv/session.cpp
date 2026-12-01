/*
 * This file is part of the PulseView project.
 *
 * Copyright (C) 2012-14 Joel Holdsworth <joel@airwebreathe.org.uk>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>

#include <cassert>
#include <memory>
#include <mutex>
#include <stdexcept>

#include <sys/stat.h>

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QUuid>

#include "devicemanager.hpp"
#include "mainwindow.hpp"
#include "session.hpp"
#include <pv/capturecollection.hpp>
#include "triggersequence.hpp"
#include "triggersettings.hpp"
#include "util.hpp"

#include "data/analog.hpp"
#include "data/analogsegment.hpp"
#include "data/decode/decoder.hpp"
#include "data/logic.hpp"
#include "data/logicsegment.hpp"
#include "data/mathsignal.hpp"
#include "data/signalbase.hpp"

#include "devices/hardwaredevice.hpp"
#include "devices/inputfile.hpp"
#include "devices/sessionfile.hpp"

#include "toolbars/mainbar.hpp"

#include "views/trace/analogsignal.hpp"
#include "views/trace/decodetrace.hpp"
#include "views/trace/logicsignal.hpp"
#include "views/trace/signal.hpp"
#include "views/trace/view.hpp"

#include <libsigrokcxx/libsigrokcxx.hpp>

#ifdef ENABLE_FLOW
#include <gstreamermm.h>
#include <libsigrokflow/libsigrokflow.hpp>
#endif

#ifdef ENABLE_DECODE
#include <libsigrokdecode/libsigrokdecode.h>
#include "data/decodesignal.hpp"
#endif

using std::bad_alloc;
using std::dynamic_pointer_cast;
using std::find_if;
using std::function;
using std::list;
using std::lock_guard;
using std::make_pair;
using std::make_shared;
using std::map;
using std::max;
using std::move;
using std::mutex;
using std::pair;
using std::recursive_mutex;
using std::runtime_error;
using std::shared_ptr;
using std::string;
#ifdef ENABLE_FLOW
using std::unique_lock;
#endif
using std::unique_ptr;
using std::vector;

using sigrok::Analog;
using sigrok::Channel;
using sigrok::ConfigKey;
using sigrok::DatafeedCallbackFunction;
using sigrok::Error;
using sigrok::InputFormat;
using sigrok::Logic;
using sigrok::Meta;
using sigrok::Packet;
using sigrok::Session;

using Glib::VariantBase;

#ifdef ENABLE_FLOW
using Gst::Bus;
using Gst::ElementFactory;
using Gst::Pipeline;
#endif

using pv::data::SignalGroup;
using pv::util::Timestamp;
using pv::views::trace::Signal;
using pv::views::trace::AnalogSignal;
using pv::views::trace::LogicSignal;

namespace pv {

shared_ptr<sigrok::Context> Session::sr_context;

Session::Session(DeviceManager &device_manager, QString name) :
	shutting_down_(false),
	device_manager_(device_manager),
	default_name_(name),
	name_(name),
	capture_state_(Stopped),
	stop_requested_(false),
	cur_samplerate_(0),
	highest_segment_id_(-1),
	out_of_memory_(false),
	data_saved_(true),
	frame_began_(false)
{
	// Use this name also for the QObject instance
	setObjectName(name_);
}

Session::~Session()
{
	shutting_down_ = true;

	// Stop and join to the thread
	stop_capture();
	if (device_ && !device_->is_busy_for(this))
		device_->disconnect_datafeed();

	// Release the device. The DeviceManager keeps the device object alive,
	// so it would otherwise stay open after the session is gone; serial
	// drivers hold their port exclusively while open, which blocks every
	// later scan and session from using the device. Never let an error
	// escape the destructor.
	if (device_) {
		try {
			device_->close();
		} catch (const sigrok::Error &e) {
			qWarning() << tr("Failed to close device: %1").arg(e.what());
		}
	}

	for (SignalGroup* group : signal_groups_) {
		group->clear();
		delete group;
	}
}

DeviceManager& Session::device_manager()
{
	return device_manager_;
}

const DeviceManager& Session::device_manager() const
{
	return device_manager_;
}

shared_ptr<sigrok::Session> Session::session() const
{
	if (!device_)
		return shared_ptr<sigrok::Session>();
	return device_->session();
}

shared_ptr<devices::Device> Session::device() const
{
	return device_;
}

void Session::set_trigger(shared_ptr<sigrok::Trigger> trigger)
{
	set_trigger(std::move(trigger), HardwareTriggerOptions());
}

bool Session::has_extended_trigger() const
{
	return device_ && read_hardware_trigger(device_->device()).mode != "default";
}

void Session::set_trigger(shared_ptr<sigrok::Trigger> trigger, const HardwareTriggerOptions &options)
{
	if (!session())
		return;
	apply_trigger_configuration(session(), device_->device(), trigger, options);
	trigger_changed();
}

QString Session::name() const
{
	return name_;
}

void Session::set_name(QString name)
{
	if (default_name_.isEmpty())
		default_name_ = name;

	name_ = name;

	// Use this name also for the QObject instance
	setObjectName(name_);

	name_changed();
}

void Session::set_custom_name(QString name)
{
	const QString trimmed = name.trimmed();
	if (trimmed.isEmpty())
		return;
	custom_name_ = true;
	set_name(trimmed);
}

QString Session::save_path() const
{
	return save_path_;
}

void Session::set_save_path(QString path)
{
	save_path_ = path;
}

const vector< shared_ptr<views::ViewBase> > Session::views() const
{
	return views_;
}

shared_ptr<views::ViewBase> Session::main_view() const
{
	return main_view_;
}

void Session::set_main_bar(shared_ptr<pv::toolbars::MainBar> main_bar)
{
	main_bar_ = main_bar;
}

shared_ptr<pv::toolbars::MainBar> Session::main_bar() const
{
	return main_bar_;
}

bool Session::data_saved() const
{
	return data_saved_;
}

void Session::save_setup(QSettings &settings) const
{
	settings.setValue("captures_per_run", captures_per_run());
	settings.setValue("stream_windows/enabled", stream_windows_enabled());
	settings.setValue("stream_windows/pretrigger", window_pretrigger_percent());
	save_software_trigger(settings, software_trigger_);
	save_trigger_settings(settings, session(), device_ ? device_->device() : nullptr);
	int i;
	int decode_signal_count = 0;
	int gen_signal_count = 0;

	// Save channels and decoders
	for (const shared_ptr<data::SignalBase>& base : signalbases_) {
#ifdef ENABLE_DECODE
		if (base->is_decode_signal()) {
			settings.beginGroup("decode_signal" + QString::number(decode_signal_count++));
			base->save_settings(settings);
			settings.endGroup();
		} else
#endif
		if (base->is_generated()) {
			settings.beginGroup("generated_signal" + QString::number(gen_signal_count++));
			settings.setValue("type", base->type());
			base->save_settings(settings);
			settings.endGroup();
		} else {
			settings.beginGroup(base->internal_name());
			base->save_settings(settings);
			settings.endGroup();
		}
	}

	settings.setValue("decode_signals", decode_signal_count);
	settings.setValue("generated_signals", gen_signal_count);

	// Save view states and their signal settings
	// Note: main_view must be saved as view0
	i = 0;
	if (main_view_) {
		settings.beginGroup("view" + QString::number(i++));
		main_view_->save_settings(settings);
		settings.endGroup();
	}

	for (const shared_ptr<views::ViewBase>& view : views_) {
		if (view != main_view_) {
			settings.beginGroup("view" + QString::number(i++));
			settings.setValue("type", view->get_type());
			view->save_settings(settings);
			settings.endGroup();
		}
	}

	settings.setValue("views", i);

	int view_id = 0;
	i = 0;
	for (const shared_ptr<views::ViewBase>& vb : views_) {
		shared_ptr<views::trace::View> tv = dynamic_pointer_cast<views::trace::View>(vb);
		if (tv) {
			for (const shared_ptr<views::trace::TimeItem>& time_item : tv->time_items()) {

				const shared_ptr<views::trace::Flag> flag =
					dynamic_pointer_cast<views::trace::Flag>(time_item);
				if (flag) {
					if (!flag->enabled())
						continue;

					settings.beginGroup("meta_obj" + QString::number(i++));
					settings.setValue("type", "time_marker");
					settings.setValue("assoc_view", view_id);
					GlobalSettings::store_timestamp(settings, "time", flag->time());
					settings.setValue("text", flag->get_text());
					settings.endGroup();
				}
			}

			if (tv->cursors_shown()) {
				settings.beginGroup("meta_obj" + QString::number(i++));
				settings.setValue("type", "selection");
				settings.setValue("assoc_view", view_id);
				const shared_ptr<views::trace::CursorPair> cp = tv->cursors();
				GlobalSettings::store_timestamp(settings, "start_time", cp->first()->time());
				GlobalSettings::store_timestamp(settings, "end_time", cp->second()->time());
				settings.endGroup();
			}
		}

		view_id++;
	}

	settings.setValue("meta_objs", i);
}

void Session::save_settings(QSettings &settings) const
{
	map<string, string> dev_info;
	list<string> key_list;

	if (device_) {
		shared_ptr<devices::HardwareDevice> hw_device =
			dynamic_pointer_cast< devices::HardwareDevice >(device_);

		if (hw_device) {
			settings.setValue("device_type", "hardware");
			settings.beginGroup("device");

			key_list.emplace_back("vendor");
			key_list.emplace_back("model");
			key_list.emplace_back("version");
			key_list.emplace_back("serial_num");
			key_list.emplace_back("connection_id");

			dev_info = device_manager_.get_device_info(device_);

			for (string& key : key_list) {
				if (dev_info.count(key))
					settings.setValue(QString::fromUtf8(key.c_str()),
							QString::fromUtf8(dev_info.at(key).c_str()));
				else
					settings.remove(QString::fromUtf8(key.c_str()));
			}

			settings.endGroup();
		}

		// Having saved the data to srzip overrides the current device. This is
		// a crappy hack around the fact that saving e.g. an imported file to
		// srzip would require changing the underlying libsigrok device
		if (!save_path_.isEmpty()) {
			QFileInfo fi = QFileInfo(QDir(save_path_), name_);
			settings.setValue("device_type", "sessionfile");
			settings.beginGroup("device");
			settings.setValue("filename", fi.absoluteFilePath());
			settings.endGroup();
		} else {
			shared_ptr<devices::SessionFile> sessionfile_device =
				dynamic_pointer_cast<devices::SessionFile>(device_);

			if (sessionfile_device) {
				settings.setValue("device_type", "sessionfile");
				settings.beginGroup("device");
				settings.setValue("filename", QString::fromStdString(
					sessionfile_device->full_name()));
				settings.endGroup();
			}

			shared_ptr<devices::InputFile> inputfile_device =
				dynamic_pointer_cast<devices::InputFile>(device_);

			if (inputfile_device) {
				settings.setValue("device_type", "inputfile");
				settings.beginGroup("device");
				inputfile_device->save_meta_to_settings(settings);
				settings.endGroup();
			}
		}

		save_setup(settings);
	}
}

void Session::restore_setup(QSettings &settings)
{
	// Reset main view, remove all other views
	if (main_view_)
		main_view_->reset_view_state();
	for (auto &v : vector< shared_ptr<views::ViewBase> >(views_)) {
		if (v != main_view_)
			remove_view(v);
	}

	// Remove generated signals and decoders
	for (shared_ptr<data::SignalBase> base : vector< shared_ptr<data::SignalBase> >(signalbases_)) {
#ifdef ENABLE_DECODE
		if (base->is_decode_signal()) {
			shared_ptr<data::DecodeSignal> ds = dynamic_pointer_cast<data::DecodeSignal>(base);
			assert(ds);
			remove_decode_signal(ds);
		} else
#endif
		if (base->is_generated()) {
			remove_generated_signal(base);
		}
	}

	set_captures_per_run(settings.value("captures_per_run", 1).toUInt());
	set_stream_windows_enabled(settings.value("stream_windows/enabled", false).toBool());
	set_window_pretrigger_percent(settings.value("stream_windows/pretrigger", 50).toUInt());
	set_software_trigger(restore_software_trigger(settings));
	// Restore channels
	for (shared_ptr<data::SignalBase> base : signalbases_) {
		settings.beginGroup(base->internal_name());
		base->restore_settings(settings);
		settings.endGroup();
	}

	if (session() && device_ && device_->device()) {
		try {
			if (restore_trigger_settings(settings, device_manager_.context(),
					device_->device(), session()))
				trigger_changed();
		} catch (const std::exception &error) {
			qWarning() << tr("Failed to restore trigger:") << error.what();
		}
	}

	// Restore generated signals
	int gen_signal_count = settings.value("generated_signals").toInt();

	for (int i = 0; i < gen_signal_count; i++) {
		settings.beginGroup("generated_signal" + QString::number(i));
		SignalBase::ChannelType type = (SignalBase::ChannelType)settings.value("type").toInt();
		shared_ptr<data::SignalBase> signal;

		if (type == SignalBase::MathChannel)
			signal = make_shared<data::MathSignal>(*this);
		else
			qWarning() << tr("Can't restore generated signal of unknown type %1 (%2)") \
				.arg((int)type) \
				.arg(settings.value("name").toString());

		if (signal) {
			add_generated_signal(signal);
			signal->restore_settings(settings);
		}

		settings.endGroup();
	}

	// Restore decoders
#ifdef ENABLE_DECODE
	int decode_signal_count = settings.value("decode_signals").toInt();

	for (int i = 0; i < decode_signal_count; i++) {
		settings.beginGroup("decode_signal" + QString::number(i));
		shared_ptr<data::DecodeSignal> signal = add_decode_signal();
		signal->restore_settings(settings);
		settings.endGroup();
	}
#endif

	// Restore views
	int views = settings.value("views").toInt();
	vector<shared_ptr<views::ViewBase>> restored_views;

	for (int i = 0; i < views; i++) {
		settings.beginGroup("view" + QString::number(i));

		shared_ptr<views::ViewBase> restored;
		if (i > 0) {
			bool valid_type;
			const int type = settings.value("type").toInt(&valid_type);
			if (valid_type && type >= 0 && type < views::ViewTypeCount) {
				const auto previous_size = views_.size();
				add_view(static_cast<views::ViewType>(type), this);
				if (views_.size() > previous_size)
					restored = views_.back();
			}
		} else
			restored = main_view_;
		if (restored)
			restored->restore_settings(settings);
		else
			qWarning() << tr("Skipping unavailable view in session setup:") << i;
		// Preserve setup indexes even when an optional view is unavailable.
		restored_views.push_back(restored);

		settings.endGroup();
	}

	// Restore meta objects like markers and cursors
	int meta_objs = settings.value("meta_objs").toInt();

	for (int i = 0; i < meta_objs; i++) {
		settings.beginGroup("meta_obj" + QString::number(i));

		shared_ptr<views::ViewBase> vb;
		shared_ptr<views::trace::View> tv;
		if (settings.contains("assoc_view")) {
			bool valid_index;
			const int index = settings.value("assoc_view").toInt(&valid_index);
			const auto &available = restored_views.empty() ? views_ : restored_views;
			if (valid_index && index >= 0 && static_cast<size_t>(index) < available.size())
				vb = available[index];
			else
				qWarning() << tr("Skipping invalid view reference in session setup.");
		}

		if (vb)
			tv = dynamic_pointer_cast<views::trace::View>(vb);

		const QString type = settings.value("type").toString();

		if ((type == "time_marker") && tv) {
			Timestamp ts = GlobalSettings::restore_timestamp(settings, "time");
			shared_ptr<views::trace::Flag> flag = tv->add_flag(ts);
			flag->set_text(settings.value("text").toString());
		}

		if ((type == "selection") && tv) {
			Timestamp start = GlobalSettings::restore_timestamp(settings, "start_time");
			Timestamp end = GlobalSettings::restore_timestamp(settings, "end_time");
			tv->set_cursors(start, end);
			tv->show_cursors();
		}

		settings.endGroup();
	}
}

void Session::restore_settings(QSettings &settings)
{
	shared_ptr<devices::Device> device;

	const QString device_type = settings.value("device_type").toString();

	if (device_type == "hardware") {
		map<string, string> dev_info;
		list<string> key_list;

		// Re-select last used device if possible but only if it's not demo
		settings.beginGroup("device");
		key_list.emplace_back("vendor");
		key_list.emplace_back("model");
		key_list.emplace_back("version");
		key_list.emplace_back("serial_num");
		key_list.emplace_back("connection_id");

		for (string key : key_list) {
			const QString k = QString::fromStdString(key);
			if (!settings.contains(k))
				continue;

			const string value = settings.value(k).toString().toStdString();
			if (!value.empty())
				dev_info.insert(make_pair(key, value));
		}

		if (dev_info.count("model") > 0)
			device = device_manager_.find_device_from_info(dev_info);

		if (device)
			set_device(device);

		settings.endGroup();

		if (device)
			restore_setup(settings);
	}

	QString filename;
	if ((device_type == "sessionfile") || (device_type == "inputfile")) {
		if (device_type == "sessionfile") {
			settings.beginGroup("device");
			filename = settings.value("filename").toString();
			settings.endGroup();

			if (QFileInfo(filename).isReadable())
				device = make_shared<devices::SessionFile>(device_manager_.context(),
					filename.toStdString());
		}

		if (device_type == "inputfile") {
			settings.beginGroup("device");
			device = make_shared<devices::InputFile>(device_manager_.context(),
				settings);
			settings.endGroup();
		}


		if (device) {
			set_device(device);
			restore_setup(settings);

			start_capture([](QString infoMessage) {
				// TODO Emulate noquote()
				qDebug() << "Session error:" << infoMessage; });

			set_name(QString::fromStdString(
				dynamic_pointer_cast<devices::File>(device)->display_name(device_manager_)));

			if (!filename.isEmpty()) {
				// Only set the save path if we load an srzip file
				if (device_type == "sessionfile")
					set_save_path(QFileInfo(filename).absolutePath());

				set_name(QFileInfo(filename).fileName());
			}
		}
	}
}

void Session::select_device(shared_ptr<devices::Device> device)
{
	try {
		if (device)
			set_device(device);
		else
			set_default_device();
	} catch (const QString &e) {
		MainWindow::show_session_error(tr("Failed to select device"), e);
	}
}

void Session::set_device(shared_ptr<devices::Device> device)
{
	assert(device);

	// Ensure we are not capturing before setting the device
	stop_capture();

	if (device_) {
		if (!device_->is_busy_for(this))
			device_->disconnect_datafeed();
		device_->close();
	}

	device_.reset();

	// Revert name back to default name (e.g. "Session 1") unless user renamed the tab
	if (!custom_name_) {
		name_ = default_name_;
		name_changed();
	}
	save_path_.clear();

	// Remove all stored data and reset all views
	for (shared_ptr<views::ViewBase> view : views_) {
		view->clear_signalbases();
#ifdef ENABLE_DECODE
		view->clear_decode_signals();
#endif
		view->reset_view_state();
	}

	for (SignalGroup* group : signal_groups_) {
		group->clear();
		delete group;
	}
	signal_groups_.clear();

	for (const shared_ptr<data::SignalData>& d : all_signal_data_)
		d->clear();

	all_signal_data_.clear();
	signalbases_.clear();
	cur_logic_segment_.reset();
	cur_analog_segments_.clear();
	logic_data_.reset();
	cur_samplerate_ = 0;

	signals_changed();

	device_ = std::move(device);
	device_reconnect_needed_ = false;
	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		capture_outcome_.clear();
		capture_error_.clear();
	}

	try {
		device_->open();
	} catch (const QString &e) {
		device_.reset();
		MainWindow::show_session_error(tr("Failed to open device"), e);
	} catch (const sigrok::Error &e) {
		device_.reset();
		MainWindow::show_session_error(tr("Failed to open device"), QString(e.what()));
	} catch (const std::exception& e) {
		device_.reset();
		MainWindow::show_session_error(tr("Failed to open device"), QString::fromUtf8(e.what()));
	}

	if (device_) {
		try {
			cur_samplerate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
		} catch (Error&) {
			// Device may not expose SAMPLERATE before capture starts.
		}

		update_signals();

		if (auto hw = dynamic_pointer_cast<devices::HardwareDevice>(device_)) {
			const RecentDevice rec = device_manager_.make_recent_device(hw);
			if (rec.is_valid()) {
				device_manager_.record_recent_device(rec);
				const auto recent = device_manager_.recent_devices();
				last_hardware_device_ = recent.empty() ? rec : recent.front();
			}
		}
	}

	device_changed();
}

void Session::attach_device_callbacks()
{
	if (!device_)
		return;

	device_->connect_datafeed([=]
		(shared_ptr<sigrok::Device> device, shared_ptr<Packet> packet) {
			data_feed_in(device, packet);
		});

	device_->set_frame_callback([this](bool begin) {
		if (begin) {
			{ lock_guard<recursive_mutex> lock(data_mutex_);
			  capture_outcome_.clear(); capture_error_.clear(); }
			feed_in_frame_begin();
		} else {
			std::vector<util::Timestamp> triggers;
			if (acquisition_received_samples_) {
				const util::Timestamp segment_duration =
					util::Timestamp(get_segment_sample_count(highest_segment_id_)) / get_samplerate();
				for (const auto& text : device_->frame_triggers()) {
					const util::Timestamp time(text);
					if (time <= segment_duration)
						triggers.push_back(time);
				}
			}
			restore_segment_triggers(triggers);
			uint64_t origin;
			if (acquisition_received_samples_ && device_->frame_origin(origin)) set_segment_origin(origin);
			feed_in_frame_end();
		}
	});
}

bool Session::rebind_reconnected_device(shared_ptr<devices::HardwareDevice> found)
{
	if (!found)
		return false;

	// Only rebind in place if the session already has hardware channels whose
	// type and index layout match the reconnected device, preserving captured
	// waveforms, decoders, math channels, and view state.
	vector<shared_ptr<data::SignalBase>> hw_signals;
	for (const auto &sb : signalbases_) {
		if (sb && sb->channel())
			hw_signals.push_back(sb);
	}
	if (hw_signals.empty())
		return false;

	bool rebound_in_place = false;
	try {
		found->open();
		const auto sr_dev = found->device();
		if (sr_dev) {
			const auto new_channels = sr_dev->channels();
			bool channels_match = (new_channels.size() == hw_signals.size());
			if (channels_match) {
				for (size_t i = 0; i < hw_signals.size(); i++) {
					const auto old_ch = hw_signals[i]->channel();
					if (!old_ch ||
						old_ch->type() != new_channels[i]->type() ||
						old_ch->index() != new_channels[i]->index()) {
						channels_match = false;
						break;
					}
				}
			}

			if (channels_match) {
				for (size_t i = 0; i < hw_signals.size(); i++)
					hw_signals[i]->set_channel(new_channels[i]);

				device_ = found;
				device_reconnect_needed_ = false;

				const RecentDevice rec = device_manager_.make_recent_device(found);
				if (rec.is_valid()) {
					device_manager_.record_recent_device(rec);
					const auto recent = device_manager_.recent_devices();
					last_hardware_device_ = recent.empty() ? rec : recent.front();
				}
				rebound_in_place = true;
			}
		}
	} catch (const QString &) {
		return false;
	} catch (const sigrok::Error &) {
		return false;
	} catch (const std::exception &) {
		return false;
	}

	if (!rebound_in_place) {
		try { found->close(); } catch (...) { }
	}
	return rebound_in_place;
}

bool Session::has_reconnect_target() const
{
	if (auto hw = dynamic_pointer_cast<devices::HardwareDevice>(device_)) {
		if (hw->hardware_device() && hw->hardware_device()->driver() &&
			hw->hardware_device()->driver()->name() != "demo")
			return true;
	}
	if (last_hardware_device_.is_valid())
		return true;
	return !device_manager_.recent_devices().empty();
}

QString Session::reconnect_target_name() const
{
	if (auto hw = dynamic_pointer_cast<devices::HardwareDevice>(device_)) {
		if (hw->hardware_device() && hw->hardware_device()->driver() &&
			hw->hardware_device()->driver()->name() != "demo")
			return QString::fromStdString(hw->display_name(device_manager_));
	}
	if (last_hardware_device_.is_valid())
		return last_hardware_device_.display_name;
	const auto recent = device_manager_.recent_devices();
	if (!recent.empty())
		return recent.front().display_name;
	return QString();
}

bool Session::reconnect_last_device(QString *error_out)
{
	stop_capture();

	RecentDevice target;
	if (auto hw = dynamic_pointer_cast<devices::HardwareDevice>(device_)) {
		const RecentDevice cur = device_manager_.make_recent_device(hw);
		if (cur.is_valid()) {
			target = cur;
			// Preserve saved serial/TCP connection params if recorded previously
			for (const auto &r : device_manager_.recent_devices()) {
				if (r.driver_name == cur.driver_name &&
					r.vendor == cur.vendor && r.model == cur.model &&
					r.serial_number == cur.serial_number && !r.conn.isEmpty()) {
					target.interface_type = r.interface_type;
					target.conn = r.conn;
					target.serialcomm = r.serialcomm;
					break;
				}
			}
			last_hardware_device_ = target;
		}
	}
	if (!target.is_valid() && last_hardware_device_.is_valid())
		target = last_hardware_device_;
	if (!target.is_valid()) {
		const auto recent = device_manager_.recent_devices();
		if (!recent.empty())
			target = recent.front();
	}
	if (!target.is_valid()) {
		if (error_out)
			*error_out = tr("No previous hardware device to reconnect to.");
		return false;
	}

	// Snapshot current capture settings before closing the stale handle
	uint64_t saved_samplerate = 0;
	uint64_t saved_limit_samples = 0;
	vector<bool> saved_channel_enabled;
	vector<QString> saved_channel_names;

	if (device_ && device_->device()) {
		const auto sr_dev = device_->device();
		try {
			saved_samplerate = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
		} catch (...) { }
		try {
			saved_limit_samples = device_->read_config<uint64_t>(ConfigKey::LIMIT_SAMPLES);
		} catch (...) { }
		for (const auto &ch : sr_dev->channels())
			saved_channel_enabled.push_back(ch->enabled());
		for (const auto &sb : signalbases_) {
			if (sb && sb->channel())
				saved_channel_names.push_back(sb->name());
		}
	}

	// Close and release the stale handle so driver_scan() does not preserve it
	if (device_) {
		if (device_->is_busy_for(this)) {
			if (error_out) {
				Session *owner = device_->capture_owner();
				*error_out = owner ?
					tr("Cannot reconnect while the device is capturing in %1.").arg(owner->name()) :
					tr("Cannot reconnect while the device is capturing in another session.");
			}
			return false;
		}
		try {
			device_->disconnect_datafeed();
			device_->close();
		} catch (...) { }
		device_.reset();
	}

	shared_ptr<devices::HardwareDevice> found =
		device_manager_.reconnect_device(target);
	if (!found) {
		device_changed();
		if (error_out) {
			*error_out = tr("Could not find %1. Check that the device is plugged in and try again.")
				.arg(target.display_name);
		}
		return false;
	}

	const bool rebound_in_place = rebind_reconnected_device(found);

	if (!rebound_in_place) {
		if (!found) {
			device_changed();
			if (error_out)
				*error_out = tr("Found %1, but failed to open it.").arg(target.display_name);
			return false;
		}
		set_device(found);
		if (!device_ || !device_->device()) {
			if (error_out)
				*error_out = tr("Found %1, but failed to open it.").arg(target.display_name);
			return false;
		}
	}

	// Restore capture settings and channel configuration
	const auto sr_dev = device_->device();
	if (saved_samplerate > 0 &&
		sr_dev->config_check(ConfigKey::SAMPLERATE, sigrok::Capability::SET)) {
		try {
			sr_dev->config_set(ConfigKey::SAMPLERATE,
				Glib::Variant<guint64>::create(saved_samplerate));
		} catch (...) { }
	}
	if (saved_limit_samples > 0 &&
		sr_dev->config_check(ConfigKey::LIMIT_SAMPLES, sigrok::Capability::SET)) {
		try {
			sr_dev->config_set(ConfigKey::LIMIT_SAMPLES,
				Glib::Variant<guint64>::create(saved_limit_samples));
		} catch (...) { }
	}
	try {
		cur_samplerate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
	} catch (Error&) { }

	const auto channels = sr_dev->channels();
	if (channels.size() == saved_channel_enabled.size()) {
		for (size_t i = 0; i < channels.size(); i++)
			channels[i]->set_enabled(saved_channel_enabled[i]);
	}
	size_t name_idx = 0;
	for (auto &sb : signalbases_) {
		if (sb && sb->channel() && name_idx < saved_channel_names.size()) {
			if (!saved_channel_names[name_idx].isEmpty())
				sb->set_name(saved_channel_names[name_idx]);
			name_idx++;
		}
	}

	device_changed();
	return true;
}

void Session::set_default_device()
{
	const list< shared_ptr<devices::HardwareDevice> > &devices =
		device_manager_.devices();

	if (devices.empty())
		return;

	// Try and find the demo device and select that by default
	const auto iter = find_if(devices.begin(), devices.end(),
		[] (const shared_ptr<devices::HardwareDevice> &d) {
			return d->hardware_device()->driver()->name() == "demo"; });
	set_device((iter == devices.end()) ? devices.front() : *iter);
}

bool Session::using_file_device() const
{
	shared_ptr<devices::SessionFile> sessionfile_device =
		dynamic_pointer_cast<devices::SessionFile>(device_);

	shared_ptr<devices::InputFile> inputfile_device =
		dynamic_pointer_cast<devices::InputFile>(device_);

	return (sessionfile_device || inputfile_device);
}

/**
 * Convert generic options to data types that are specific to InputFormat.
 *
 * @param[in] user_spec Vector of tokenized words, string format.
 * @param[in] fmt_opts Input format's options, result of InputFormat::options().
 *
 * @return Map of options suitable for InputFormat::create_input().
 */
map<string, Glib::VariantBase>
Session::input_format_options(vector<string> user_spec,
		map<string, shared_ptr<Option>> fmt_opts)
{
	map<string, Glib::VariantBase> result;

	for (auto& entry : user_spec) {
		/*
		 * Split key=value specs. Accept entries without separator
		 * (for simplified boolean specifications).
		 */
		string key, val;
		size_t pos = entry.find("=");
		if (pos == std::string::npos) {
			key = entry;
			val = "";
		} else {
			key = entry.substr(0, pos);
			val = entry.substr(pos + 1);
		}

		/*
		 * Skip user specifications that are not a member of the
		 * format's set of supported options. Have the text input
		 * spec converted to the required input format specific
		 * data type.
		 */
		auto found = fmt_opts.find(key);
		if (found == fmt_opts.end()) {
			qCritical() << "Supplied input option" << QString::fromStdString(key) <<
				"is not a valid option for this input module, it will be ignored!";
			continue;
		}

		shared_ptr<Option> opt = found->second;
		result[key] = opt->parse_string(val);
	}

	return result;
}

void Session::load_init_file(const string &file_name,
	const string &format, const string &setup_file_name)
{
	shared_ptr<InputFormat> input_format;
	map<string, Glib::VariantBase> input_opts;

	if (!format.empty()) {
		const map<string, shared_ptr<InputFormat> > formats =
			device_manager_.context()->input_formats();
		auto user_opts = pv::util::split_string(format, ":");
		string user_name = user_opts.front();
		user_opts.erase(user_opts.begin());
		const auto iter = find_if(formats.begin(), formats.end(),
			[&](const pair<string, shared_ptr<InputFormat> > f) {
				return f.first == user_name; });
		if (iter == formats.end()) {
			MainWindow::show_session_error(tr("Error"),
				tr("Unexpected input format: %1").arg(QString::fromStdString(format)));
			return;
		}
		input_format = (*iter).second;
		input_opts = input_format_options(user_opts,
			input_format->options());
	}

	load_file(QString::fromStdString(file_name), QString::fromStdString(setup_file_name),
		input_format, input_opts);
}

void Session::load_file(QString file_name, QString setup_file_name,
	shared_ptr<sigrok::InputFormat> format, const map<string, Glib::VariantBase> &options)
{
	const QString errorMessage(
		QString("Failed to load file %1").arg(file_name));

	// In the absence of a caller's format spec, try to auto detect.
	// Assume "sigrok session file" upon lookup miss.
	if (!format && !CaptureCollection::is_collection(file_name))
		format = device_manager_.context()->input_format_match(file_name.toStdString());
	try {
		if (format)
			set_device(shared_ptr<devices::Device>(
				new devices::InputFile(
					device_manager_.context(),
					file_name.toStdString(),
					format, options)));
		else
			set_device(shared_ptr<devices::Device>(
				new devices::SessionFile(
					device_manager_.context(),
					file_name.toStdString())));
	} catch (Error& e) {
		MainWindow::show_session_error(tr("Failed to load %1").arg(file_name), e.what());
		return;
	}

	if (!device_)
		return;

	if (!setup_file_name.isEmpty() &&
		QFileInfo::exists(setup_file_name) && QFileInfo(setup_file_name).isReadable()) {
		QSettings settings_storage(setup_file_name, QSettings::IniFormat);
		restore_setup(settings_storage);
	}

	main_bar_->update_device_list();

	start_capture([&, errorMessage](QString infoMessage) {
		Q_EMIT session_error_raised(errorMessage, infoMessage); });

	// Only set save path if we loaded an srzip file
	if (dynamic_pointer_cast<devices::SessionFile>(device_))
		set_save_path(QFileInfo(file_name).absolutePath());

	set_name(QFileInfo(file_name).fileName());
}

Session::capture_state Session::get_capture_state() const
{
	lock_guard<mutex> lock(sampling_mutex_);
	return capture_state_;
}

QString Session::capture_outcome() const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	return capture_outcome_;
}

QString Session::capture_error() const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	return capture_error_;
}

bool Session::device_needs_reconnect() const
{
	return device_reconnect_needed_.load();
}

void Session::start_capture(function<void (const QString)> error_handler)
{
	if (!device_) {
		error_handler(tr("No active device set, can't start acquisition."));
		return;
	}

	stop_capture();

	// Check that at least one channel is enabled
	if (device_needs_reconnect()) {
		error_handler(tr("Device disconnected. Reconnect USB, then use Connect to Device, Scan, and select the analyzer again."));
		return;
	}
	const shared_ptr<sigrok::Device> sr_dev = device_->device();
	if (sr_dev) {
		const auto channels = sr_dev->channels();
		if (!any_of(channels.begin(), channels.end(),
			[](shared_ptr<Channel> channel) {
				return channel->enabled(); })) {
			error_handler(tr("No channels enabled."));
			return;
		}
	}

	if (!annotations_.empty()) {
		annotations_.clear();
		Q_EMIT annotations_changed();
	}

	active_capture_count_ = using_file_device() ? 1 : captures_per_run();
	active_window_mode_ = stream_windows_enabled() && !using_file_device();
	if (active_capture_count_ > 1) {
		if (!sr_dev) { error_handler(tr("No digital device is available.")); return; }
		bool digital = false;
		for (const auto& channel : sr_dev->channels()) {
			if (!channel->enabled()) continue;
			if (channel->type() != sigrok::ChannelType::LOGIC) {
				error_handler(tr("Repeated captures require a finite digital acquisition."));
				return;
			}
			digital = true;
		}
		bool continuous = false;
		try {
			if (sr_dev->config_check(sigrok::ConfigKey::CONTINUOUS, sigrok::Capability::GET))
				continuous = g_variant_get_boolean(sr_dev->config_get(sigrok::ConfigKey::CONTINUOUS).gobj());
		} catch (const sigrok::Error&) { }
		bool finite = false;
		try {
			for (const auto key : {sigrok::ConfigKey::LIMIT_SAMPLES, sigrok::ConfigKey::LIMIT_MSEC})
				if (sr_dev->config_check(key, sigrok::Capability::GET) &&
					g_variant_get_uint64(sr_dev->config_get(key).gobj())) finite = true;
		} catch (const sigrok::Error&) { }
		if (!digital || continuous || !finite) {
			error_handler(tr("Repeated captures require a finite digital acquisition."));
			return;
		}
	}
	if (active_window_mode_) {
		try { prepare_stream_windows(); }
		catch (const std::exception& error) { error_handler(QString::fromUtf8(error.what())); return; }
	}


	if (!device_->try_acquire_capture(this)) {
		Session *owner = device_->capture_owner();
		error_handler(owner ?
			tr("Device is currently capturing in %1.").arg(owner->name()) :
			tr("Device is currently busy in another session."));
		return;
	}
	attach_device_callbacks();

	const auto previous_start_time = acq_start_time_;
	acq_start_time_ = Glib::DateTime::create_now_local();

	// Publish startup before the worker starts: Stop must also cancel a start
	// or the quiet interval between two acquisitions.
	{ lock_guard<mutex> lock(sampling_mutex_); stop_requested_ = false; }
	acq_time_.start();
	set_capture_state(AwaitingTrigger);
	try {
		sampling_thread_ = std::thread(&Session::sample_thread_proc, this, error_handler);
	} catch (const std::exception& error) {
		acq_start_time_ = previous_start_time;
		device_->disconnect_datafeed();
		device_->release_capture(this);
		set_capture_state(Stopped);
		error_handler(QString::fromUtf8(error.what()));
		return;
	}

	// Revert name back to default name (e.g. "Session 1") for real devices
	// as the (possibly saved) data is gone. File devices keep their name.
	shared_ptr<devices::HardwareDevice> hw_device =
		dynamic_pointer_cast< devices::HardwareDevice >(device_);

	if (hw_device) {
		if (!custom_name_) {
			name_ = default_name_;
			name_changed();
		}
		save_path_.clear();
	}
}

bool Session::stop_requested() const
{
	lock_guard<mutex> lock(sampling_mutex_);
	return stop_requested_;
}

bool Session::set_captures_per_run(unsigned count)
{
	if (!count || count > 10000 || get_capture_state() != Stopped) return false;
	if (captures_per_run_.exchange(count) != count) captures_per_run_changed(count);
	return true;
}

bool Session::set_stream_windows_enabled(bool enabled)
{
	if (get_capture_state() != Stopped) return false;
	if (stream_windows_enabled_.exchange(enabled) != enabled) stream_windows_changed();
	return true;
}

bool Session::set_window_pretrigger_percent(unsigned percent)
{
	if (!percent || percent > 90 || get_capture_state() != Stopped) return false;
	if (window_pretrigger_percent_.exchange(percent) != percent) stream_windows_changed();
	return true;
}

bool Session::segment_sample_origin(uint32_t segment, uint64_t& origin) const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	if (segment >= segment_origins_.size() || !segment_origins_[segment].known) return false;
	origin = segment_origins_[segment].sample;
	return true;
}

void Session::set_segment_origin(uint64_t origin)
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	if (highest_segment_id_ < 0) return;
	if (segment_origins_.size() <= size_t(highest_segment_id_)) segment_origins_.resize(highest_segment_id_ + 1);
	segment_origins_[highest_segment_id_].known = true;
	segment_origins_[highest_segment_id_].sample = origin;
}

uint32_t Session::captured_segment_count() const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	return segment_sample_count_.size();
}

QString Session::segment_capture_outcome(uint32_t segment) const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	return segment < segment_outcomes_.size() ? segment_outcomes_[segment].status : capture_outcome_;
}

QString Session::segment_capture_error(uint32_t segment) const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	return segment < segment_outcomes_.size() ? segment_outcomes_[segment].error : capture_error_;
}

void Session::record_segment_outcome()
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	if (!acquisition_received_samples_ || highest_segment_id_ < 0) return;
	if (segment_outcomes_.size() <= size_t(highest_segment_id_))
		segment_outcomes_.resize(highest_segment_id_ + 1);
	segment_outcomes_[highest_segment_id_] = {capture_outcome_.isEmpty() ?
		(stop_requested() ? QString("stopped") : QString("complete")) : capture_outcome_, capture_error_};
}

void Session::restore_segment_triggers(const vector<util::Timestamp>& triggers)
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	if (highest_segment_id_ < 0) return;
	for (const auto& time : triggers) {
		trigger_list_.emplace_back(highest_segment_id_, time);
		trigger_event(highest_segment_id_, time);
	}
}

void Session::request_stop_capture()
{
	{
		lock_guard<mutex> lock(sampling_mutex_);
		if (capture_state_ == Stopped || stop_requested_)
			return;
		stop_requested_ = true;
	}
	try {
		if (device_ && device_->capture_owner() == this)
			device_->stop();
	} catch (...) {
		// Keep the request latched if start is still in progress. The worker
		// checks it again after start and before every subsequent acquisition.
		throw;
	}
}

void Session::stop_capture()
{
	if (get_capture_state() != Stopped)
		request_stop_capture();

	// Check that sampling stopped
	if (sampling_thread_.joinable())
		sampling_thread_.join();
}

void Session::register_view(shared_ptr<views::ViewBase> view)
{
	if (views_.empty())
		main_view_ = view;

	views_.push_back(view);

	// Add all device signals
	update_signals();

	// Add all other signals
	vector< shared_ptr<data::SignalBase> > view_signalbases = view->signalbases();

	for (const shared_ptr<data::SignalBase>& signalbase : signalbases_) {
		const int sb_exists = count_if(
			view_signalbases.cbegin(), view_signalbases.cend(),
			[&](const shared_ptr<data::SignalBase> &sb) {
				return sb == signalbase;
			});

		// Add the signal to the view if it doesn't have it yet
		if (!sb_exists)
			switch (signalbase->type()) {
			case data::SignalBase::AnalogChannel:
			case data::SignalBase::LogicChannel:
			case data::SignalBase::MathChannel:
				view->add_signalbase(signalbase);
				break;
			case data::SignalBase::DecodeChannel:
#ifdef ENABLE_DECODE
				view->add_decode_signal(dynamic_pointer_cast<data::DecodeSignal>(signalbase));
#endif
				break;
			}
	}

	signals_changed();
}

void Session::deregister_view(shared_ptr<views::ViewBase> view)
{
	views_.erase(std::remove_if(views_.begin(), views_.end(),
		[&](shared_ptr<views::ViewBase> v) { return v == view; }),
		views_.end());

	if (views_.empty()) {
		main_view_.reset();

		// Without a view there can be no main bar
		main_bar_.reset();
	}
}

bool Session::has_view(shared_ptr<views::ViewBase> view)
{
	for (shared_ptr<views::ViewBase>& v : views_)
		if (v == view)
			return true;

	return false;
}

double Session::get_samplerate() const
{
	// Capture replacement clears the segment containers under this same lock.
	lock_guard<recursive_mutex> lock(data_mutex_);
	double samplerate = 0.0;

	for (const shared_ptr<pv::data::SignalData>& d : all_signal_data_) {
		assert(d);
		const vector< shared_ptr<pv::data::Segment> > segments =
			d->segments();
		for (const shared_ptr<pv::data::Segment>& s : segments)
			samplerate = max(samplerate, s->samplerate());
	}
	if (samplerate == 0.0) {
		const uint64_t configured = cur_samplerate_.load();
		if (configured > 0)
			samplerate = static_cast<double>(configured);
	}
	// If there is no sample rate given we use samples as unit
	if (samplerate == 0.0)
		samplerate = 1.0;

	return samplerate;
}

bool Session::has_known_samplerate() const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	for (const shared_ptr<pv::data::SignalData>& d : all_signal_data_) {
		assert(d);
		for (const shared_ptr<pv::data::Segment>& s : d->segments())
			if (s->samplerate() > 0)
				return true;
	}
	return cur_samplerate_.load() > 0;
}

void Session::set_configured_samplerate(uint64_t rate)
{
	cur_samplerate_ = rate;
	samplerate_changed();
}

Glib::DateTime Session::get_acquisition_start_time() const
{
	return acq_start_time_;
}

uint32_t Session::get_highest_segment_id() const
{
	return highest_segment_id_;
}

uint64_t Session::get_segment_sample_count(uint32_t segment_id) const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	if (segment_id < segment_sample_count_.size())
		return segment_sample_count_[segment_id];
	else
		return 0;
}

vector<util::Timestamp> Session::get_triggers(uint32_t segment_id) const
{
	lock_guard<recursive_mutex> lock(data_mutex_);
	vector<util::Timestamp> result;

	for (const pair<uint32_t, util::Timestamp>& entry : trigger_list_)
		if (entry.first == segment_id)
			result.push_back(entry.second);

	return result;
}

const vector< shared_ptr<data::SignalBase> > Session::signalbases() const
{
	return signalbases_;
}

uint32_t Session::get_signal_count(data::SignalBase::ChannelType type) const
{
	return count_if(signalbases_.begin(), signalbases_.end(),
		[&] (shared_ptr<SignalBase> sb) { return sb->type() == type; });
}

uint32_t Session::get_next_signal_index(data::SignalBase::ChannelType type)
{
	next_index_list_[type]++;
	return next_index_list_[type];
}

void Session::add_generated_signal(shared_ptr<data::SignalBase> signal)
{
	signalbases_.push_back(signal);

	for (shared_ptr<views::ViewBase>& view : views_)
		view->add_signalbase(signal);

	update_signals();
}

void Session::remove_generated_signal(shared_ptr<data::SignalBase> signal)
{
	if (shutting_down_)
		return;

	signalbases_.erase(std::remove_if(signalbases_.begin(), signalbases_.end(),
		[&](shared_ptr<data::SignalBase> s) { return s == signal; }),
		signalbases_.end());

	for (shared_ptr<views::ViewBase>& view : views_)
		view->remove_signalbase(signal);

	update_signals();
}

#ifdef ENABLE_DECODE
shared_ptr<data::DecodeSignal> Session::add_decode_signal()
{
	shared_ptr<data::DecodeSignal> signal;

	try {
		// Create the decode signal
		signal = make_shared<data::DecodeSignal>(*this);

		signalbases_.push_back(signal);

		// Add the decode signal to all views
		for (shared_ptr<views::ViewBase>& view : views_)
			view->add_decode_signal(signal);
	} catch (runtime_error& e) {
		remove_decode_signal(signal);
		return nullptr;
	}

	signals_changed();

	return signal;
}

void Session::remove_decode_signal(shared_ptr<data::DecodeSignal> signal)
{
	if (shutting_down_)
		return;

	signalbases_.erase(std::remove_if(signalbases_.begin(), signalbases_.end(),
		[&](shared_ptr<data::SignalBase> s) { return s == signal; }),
		signalbases_.end());

	for (shared_ptr<views::ViewBase>& view : views_)
		view->remove_decode_signal(signal);

	signals_changed();
}
#endif

bool Session::all_segments_complete(uint32_t segment_id) const
{
	bool all_complete = true;

	for (const shared_ptr<data::SignalBase>& base : signalbases_)
		if (!base->segment_is_complete(segment_id))
			all_complete = false;

	return all_complete;
}

MetadataObjManager* Session::metadata_obj_manager()
{
	return &metadata_obj_manager_;
}

const std::vector<Session::TimeAnnotation>& Session::annotations() const
{
	return annotations_;
}

void Session::set_annotations(std::vector<TimeAnnotation> annotations)
{
	annotations_ = std::move(annotations);
	Q_EMIT annotations_changed();
}

void Session::add_annotation(const util::Timestamp &start_time,
	const util::Timestamp &end_time, const QString &text)
{
	const util::Timestamp t0 = (start_time <= end_time) ? start_time : end_time;
	const util::Timestamp t1 = (start_time <= end_time) ? end_time : start_time;
	annotations_.push_back(TimeAnnotation{
		QUuid::createUuid().toString(QUuid::WithoutBraces),
		t0,
		t1,
		text
	});
	Q_EMIT annotations_changed();
}

bool Session::update_annotation(const QString &id, const QString &text)
{
	for (auto &ann : annotations_) {
		if (ann.id == id) {
			ann.text = text;
			Q_EMIT annotations_changed();
			return true;
		}
	}
	return false;
}

bool Session::remove_annotation(const QString &id)
{
	for (auto it = annotations_.begin(); it != annotations_.end(); ++it) {
		if (it->id == id) {
			annotations_.erase(it);
			Q_EMIT annotations_changed();
			return true;
		}
	}
	return false;
}

void Session::set_capture_state(capture_state state)
{
	{
		lock_guard<mutex> lock(sampling_mutex_);
		if (state == capture_state_)
			return;
		capture_state_ = state;
		if (state == Stopped)
			stop_requested_ = false;
	}

	if (state == Running && !acq_time_.isValid())
		acq_time_.start();
	if (state == Stopped)
		qDebug("Acquisition took %.2f s", acq_time_.elapsed() / 1000.);

	capture_state_changed(state);
}

void Session::update_signals()
{
	lock_guard<recursive_mutex> lock(data_mutex_);

	const shared_ptr<sigrok::Device> sr_dev = device_ ? device_->device() : nullptr;
	if (!sr_dev) {
		signalbases_.clear();
		logic_data_.reset();
		for (shared_ptr<views::ViewBase>& view : views_) {
			view->clear_signalbases();
#ifdef ENABLE_DECODE
			view->clear_decode_signals();
#endif
		}
		return;
	}

	// Detect what data types we will receive
	auto channels = sr_dev->channels();
	unsigned int logic_channel_count = count_if(
		channels.begin(), channels.end(),
		[] (shared_ptr<Channel> channel) {
			return channel->type() == sigrok::ChannelType::LOGIC; });

	// Create a common data container for the logic signalbases
	if (logic_channel_count == 0) {
		logic_data_.reset();
	} else if (!logic_data_ ||
		logic_data_->num_channels() != logic_channel_count) {
		logic_data_.reset(new data::Logic(logic_channel_count));
		assert(logic_data_);
	}

	// Create signalbases if necessary
	for (auto channel : sr_dev->channels()) {

		// Try to find the channel in the list of existing signalbases
		const auto iter = find_if(signalbases_.cbegin(), signalbases_.cend(),
			[&](const shared_ptr<SignalBase> &sb) { return sb->channel() == channel; });

		// Not found, let's make a signalbase for it
		if (iter == signalbases_.cend()) {
			shared_ptr<SignalBase> signalbase;
			switch(channel->type()->id()) {
			case SR_CHANNEL_LOGIC:
				signalbase = make_shared<data::SignalBase>(channel, data::SignalBase::LogicChannel);
				signalbases_.push_back(signalbase);

				all_signal_data_.insert(logic_data_);
				signalbase->set_data(logic_data_);

				connect(this, SIGNAL(capture_state_changed(int)),
					signalbase.get(), SLOT(on_capture_state_changed(int)));
				connect(signalbase.get(), SIGNAL(enabled_changed(bool)),
					this, SIGNAL(signals_changed()));
				break;

			case SR_CHANNEL_ANALOG:
				signalbase = make_shared<data::SignalBase>(channel, data::SignalBase::AnalogChannel);
				signalbases_.push_back(signalbase);

				shared_ptr<data::Analog> data(new data::Analog());
				all_signal_data_.insert(data);
				signalbase->set_data(data);

				connect(this, SIGNAL(capture_state_changed(int)),
					signalbase.get(), SLOT(on_capture_state_changed(int)));
				connect(signalbase.get(), SIGNAL(enabled_changed(bool)),
					this, SIGNAL(signals_changed()));
				break;
			}
		}
	}

	// Create and assign default signal groups if needed
	if (signal_groups_.empty()) {
		for (auto& entry : sr_dev->channel_groups()) {
			const shared_ptr<sigrok::ChannelGroup>& group = entry.second;

			if (group->channels().size() <= 1)
				continue;

			SignalGroup* sg = new SignalGroup(QString::fromStdString(entry.first));
			for (const shared_ptr<sigrok::Channel>& channel : group->channels()) {
				for (shared_ptr<data::SignalBase> s : signalbases_) {
					if (s->channel() == channel) {
						sg->append_signal(s);
						break;
					}
				}
			}
			signal_groups_.emplace_back(sg);
		}
	}

	// Update all views
	for (shared_ptr<views::ViewBase>& viewbase : views_) {
		vector< shared_ptr<SignalBase> > view_signalbases =
				viewbase->signalbases();

		// Add all non-decode signalbases that don't yet exist in the view
		for (shared_ptr<SignalBase>& session_sb : signalbases_) {
			if (session_sb->type() == SignalBase::DecodeChannel)
				continue;

			const auto iter = find_if(view_signalbases.cbegin(), view_signalbases.cend(),
				[&](const shared_ptr<SignalBase> &sb) { return sb == session_sb; });

			if (iter == view_signalbases.cend())
				viewbase->add_signalbase(session_sb);
		}

		// Remove all non-decode signalbases that no longer exist
		for (shared_ptr<SignalBase>& view_sb : view_signalbases) {
			if (view_sb->type() == SignalBase::DecodeChannel)
				continue;

			const auto iter = find_if(signalbases_.cbegin(), signalbases_.cend(),
				[&](const shared_ptr<SignalBase> &sb) {	return sb == view_sb; });

			if (iter == signalbases_.cend())
				viewbase->remove_signalbase(view_sb);
		}
	}

	signals_changed();
}

shared_ptr<data::SignalBase> Session::signalbase_from_channel(
	shared_ptr<sigrok::Channel> channel) const
{
	for (shared_ptr<data::SignalBase> sig : signalbases_) {
		assert(sig);
		if (sig->channel() == channel)
			return sig;
	}
	return shared_ptr<data::SignalBase>();
}

void Session::sample_thread_proc(function<void (const QString)> error_handler)
try
{
	assert(error_handler);

	// Replace the previous acquisition only after this worker exists. If
	// thread construction fails, its samples and metadata remain available.
	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		capture_outcome_.clear();
		capture_error_.clear();
		for (const shared_ptr<data::SignalData>& d : all_signal_data_)
			d->clear();
		trigger_list_.clear();
		segment_sample_count_.clear();
		segment_outcomes_.clear();
		segment_origins_.clear();
	}

#ifdef ENABLE_FLOW
	pipeline_ = Pipeline::create();

	source_ = ElementFactory::create_element("filesrc", "source");
	sink_ = RefPtr<AppSink>::cast_dynamic(ElementFactory::create_element("appsink", "sink"));

	pipeline_->add(source_)->add(sink_);
	source_->link(sink_);

	source_->set_property("location", Glib::ustring("/tmp/dummy_binary"));

	sink_->set_property("emit-signals", TRUE);
	sink_->signal_new_sample().connect(sigc::mem_fun(*this, &Session::on_gst_new_sample));

	// Get the bus from the pipeline and add a bus watch to the default main context
	RefPtr<Bus> bus = pipeline_->get_bus();
	bus->add_watch(sigc::mem_fun(this, &Session::on_gst_bus_message));

	// Start pipeline and Wait until it finished processing
	pipeline_done_interrupt_ = false;
	pipeline_->set_state(Gst::STATE_PLAYING);

	unique_lock<mutex> pipeline_done_lock_(pipeline_done_mutex_);
	pipeline_done_cond_.wait(pipeline_done_lock_);

	// Let the pipeline free all resources
	pipeline_->set_state(Gst::STATE_NULL);

#else
	if (!device_)
		return;

	try {
		cur_samplerate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
	} catch (Error& e) {
		cur_samplerate_ = 0;
	}

	out_of_memory_ = false;

	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		cur_logic_segment_.reset();
		cur_analog_segments_.clear();
		for (shared_ptr<data::SignalBase> sb : signalbases_)
			sb->clear_sample_data();
	}
	highest_segment_id_ = -1;
	frame_began_ = false;
	acquisition_received_samples_ = false;
	window_packet_error_.clear();

	if (active_window_mode_) {
		sample_stream_windows();
	} else {
		// In multi-run capture series (active_capture_count_ > 1), series_frame_
		// synthesizes frame boundaries around each individual acquisition so all
		// runs become segments in one session and SR_DF_END seals each segment.
		unsigned completed = 0;
		series_frame_ = active_capture_count_ > 1;
		for (unsigned run = 0; run < active_capture_count_ && !stop_requested(); ++run) {
			if (series_frame_) {
				{ lock_guard<recursive_mutex> lock(data_mutex_);
				  capture_outcome_.clear(); capture_error_.clear(); }
				feed_in_frame_begin();
			}
			set_capture_state((device_->session()->trigger() || has_extended_trigger()) ?
				AwaitingTrigger : Running);
			capture_series_progress(run + 1, active_capture_count_);
			if (stop_requested()) break;
			acquisition_received_samples_ = false;
			acquisition_end_received_ = false;
			device_->start();
			if (stop_requested()) device_->stop();
			try { device_->run(); }
			catch (const QString& error) { throw std::runtime_error(error.toStdString()); }
			if (!window_packet_error_.isEmpty()) {
				lock_guard<recursive_mutex> lock(data_mutex_);
				capture_outcome_ = "error"; capture_error_ = window_packet_error_;
			}
			if (series_frame_ && !acquisition_end_received_ && !stop_requested()) {
				lock_guard<recursive_mutex> lock(data_mutex_);
				capture_outcome_ = "error";
				capture_error_ = tr("The acquisition ended without an end marker; the capture series was stopped.");
			}
			if (series_frame_ && frame_began_) feed_in_frame_end();
			if (series_frame_) {
				{ lock_guard<recursive_mutex> lock(data_mutex_);
				  if (capture_outcome_.isEmpty())
					  capture_outcome_ = stop_requested() ? "stopped" : "complete"; }
				record_segment_outcome();
			}
			QString run_outcome = capture_outcome();
			if (active_capture_count_ > 1 && !acquisition_received_samples_ && !stop_requested() &&
					(run_outcome.isEmpty() || run_outcome == "complete")) {
				lock_guard<recursive_mutex> lock(data_mutex_);
				capture_outcome_ = "error";
				capture_error_ = tr("The acquisition ended without sample data; the capture series was stopped.");
				run_outcome = capture_outcome_;
			}
			++completed;
			if (stop_requested() || (!run_outcome.isEmpty() && run_outcome != "complete"))
				break;
		}
		series_frame_ = false;
		const QString final_outcome = capture_outcome();
		if (active_capture_count_ > 1 && completed < active_capture_count_ &&
				(final_outcome.isEmpty() || final_outcome == "complete")) {
			lock_guard<recursive_mutex> lock(data_mutex_);
			capture_outcome_ = "stopped";
		}
	}
	if (device_) {
		device_->disconnect_datafeed();
		device_->release_capture(this);
	}
	set_capture_state(Stopped);

	// Confirm that SR_DF_END was received
	if (cur_logic_segment_)
		qDebug() << "WARNING: SR_DF_END was not received.";
#endif

	// Optimize memory usage
	free_unused_memory();

	// We now have unsaved data unless we just "captured" from a file
	shared_ptr<devices::File> file_device =
		dynamic_pointer_cast<devices::File>(device_);

	if (!file_device)
		data_saved_ = false;

	if (out_of_memory_)
		error_handler(tr("Out of memory, acquisition stopped."));
	const QString capture_problem = capture_error();
	if (!capture_problem.isEmpty())
		Q_EMIT session_error_raised(tr("Capture incomplete"), capture_problem +
			tr("\nThe received samples can be saved as a partial capture."));
}
catch (const std::exception &error)
{
	// Standard exceptions (including allocation/configuration failures) must
	// not escape std::thread and terminate the entire application.
	const QString problem = dynamic_cast<const bad_alloc *>(&error) ?
		tr("Out of memory, acquisition stopped.") : QString::fromUtf8(error.what());
	try {
		if (device_)
			device_->stop();
	} catch (...) {
		qWarning() << tr("Failed to stop acquisition after a capture error.");
	}
	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		capture_outcome_ = "error";
		capture_error_ = problem;
		data_saved_ = false;
	}
	if (frame_began_) feed_in_frame_end();
	if (cur_logic_segment_ || !cur_analog_segments_.empty()) record_segment_outcome();
	series_frame_ = false;
	if (device_) {
		device_->disconnect_datafeed();
		device_->release_capture(this);
	}
	set_capture_state(Stopped);
	error_handler(problem);
}

bool Session::set_software_trigger(const SoftwareTrigger& config)
{
	if (get_capture_state() != Stopped) return false;
	software_trigger_ = config;
	stream_windows_changed();
	return true;
}

void Session::prepare_stream_windows()
{
	const auto device = device_->device();
	if (!device || !session() || has_extended_trigger())
		throw std::runtime_error("Stream windows require standard digital trigger conditions.");
	if (!device_->can_stream_continuously())
		throw std::runtime_error("This device does not expose continuous acquisition controls for Stream windows.");
	for (const auto& channel : device->channels())
		if (channel->enabled() && channel->type() != sigrok::ChannelType::LOGIC)
			throw std::runtime_error("Stream windows support digital inputs only.");
	if (device->config_check(ConfigKey::DATA_SOURCE, sigrok::Capability::GET) &&
		Glib::VariantBase::cast_dynamic<Glib::Variant<Glib::ustring>>(device->config_get(ConfigKey::DATA_SOURCE)).get() != "Stream")
		throw std::runtime_error("Select Stream mode before enabling software capture windows.");
	window_rate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
	window_depth_ = device_->read_config<uint64_t>(ConfigKey::LIMIT_SAMPLES);
	if (!window_depth_) {
		const auto msec = device_->read_config<uint64_t>(ConfigKey::LIMIT_MSEC);
		if (msec && window_rate_ > UINT64_MAX / msec)
			throw std::runtime_error("Stream window duration is too large.");
		window_depth_ = msec * window_rate_ / 1000;
	}
	if (!window_rate_ || window_depth_ < 2 || window_depth_ > std::numeric_limits<size_t>::max() / 8 ||
		!device->config_check(ConfigKey::LIMIT_SAMPLES, sigrok::Capability::SET))
		throw std::runtime_error("Stream windows need a finite sample depth of at least two samples and a known sample rate.");
	const auto percent = window_pretrigger_percent();
	window_pre_ = std::max<uint64_t>(1, window_depth_ / 100 * percent + window_depth_ % 100 * percent / 100);
	window_stages_.clear();
	if (software_trigger_.enabled) {
		uint64_t enabled = 0;
		for (const auto& channel : device->channels())
			if (channel->enabled() && channel->type() == sigrok::ChannelType::LOGIC && channel->index() < 64)
				enabled |= UINT64_C(1) << channel->index();
		window_stages_.push_back(compile_software_trigger(software_trigger_, window_rate_, enabled));
		return;
	}
	const auto trigger = session()->trigger();
	if (!trigger || trigger->stages().empty() || trigger->stages().size() > 64)
		throw std::runtime_error("Configure a standard digital trigger with one to 64 stages.");
	for (const auto& stage : trigger->stages()) {
		data::WindowTriggerStage next;
		if (stage->matches().empty()) throw std::runtime_error("Empty software trigger stage.");
		for (const auto& match : stage->matches()) {
			const auto channel = match->channel();
			if (!channel->enabled() || channel->type() != sigrok::ChannelType::LOGIC || channel->index() >= 64)
				throw std::runtime_error("Every software trigger channel must be an enabled digital input below D64.");
			const auto bit = UINT64_C(1) << channel->index();
			switch (match->type()->id()) {
			case SR_TRIGGER_ZERO: next.low |= bit; break;
			case SR_TRIGGER_ONE: next.high |= bit; break;
			case SR_TRIGGER_RISING: next.rising |= bit; break;
			case SR_TRIGGER_FALLING: next.falling |= bit; break;
			case SR_TRIGGER_EDGE: next.edge |= bit; break;
			default: throw std::runtime_error("Unsupported software trigger condition.");
			}
		}
		window_stages_.push_back(next);
	}
}

void Session::sample_stream_windows()
{
	const auto backend = session();
	const auto trigger = backend->trigger();
	std::function<void()> restore_limits;
	const auto restore = [&] {
		backend->set_trigger(trigger);
		if (restore_limits) restore_limits();
	};
	window_extractor_.reset();
	window_packet_error_.clear();
	window_target_stop_ = false;
	acquisition_end_received_ = false;
	series_frame_ = false;
	bool started = false, ran = false;
	try {
		// Clear hardware triggers and suspend sample/time limits so the device
		// streams continuously while StreamWindows slices triggered windows in software.
		backend->set_trigger(nullptr);
		restore_limits = device_->suspend_capture_limits();
		capture_series_progress(1, active_capture_count_);
		if (!stop_requested()) {
			set_capture_state(AwaitingTrigger);
			device_->start(); started = true;
			if (stop_requested()) device_->stop();
			try { device_->run(); } catch (const QString& error) { throw std::runtime_error(error.toStdString()); }
			ran = true;
		}
		if (!window_packet_error_.isEmpty()) {
			lock_guard<recursive_mutex> lock(data_mutex_);
			capture_outcome_ = "error"; capture_error_ = window_packet_error_;
		} else if (!acquisition_end_received_ && started && !stop_requested()) {
			lock_guard<recursive_mutex> lock(data_mutex_);
			capture_outcome_ = "error"; capture_error_ = tr("Continuous source ended without an end marker.");
		} else {
			lock_guard<recursive_mutex> lock(data_mutex_);
			const bool benign = capture_outcome_.isEmpty() || capture_outcome_ == "stopped" || capture_outcome_ == "complete";
			if (benign) {
				if (window_target_stop_) capture_outcome_ = "complete";
				else if (stop_requested()) capture_outcome_ = "stopped";
				else { capture_outcome_ = "error"; capture_error_ = tr("Continuous input ended before the requested windows were captured."); }
			}
		}
		if (window_extractor_) window_extractor_->finish();
		window_extractor_.reset();
		try { restore(); }
		catch (const std::exception& error) {
			lock_guard<recursive_mutex> lock(data_mutex_);
			// Preserve an informative transport failure instead of replacing a
			// disconnect/timeout with the secondary configuration failure.
			if (capture_outcome_.isEmpty() || capture_outcome_ == "complete" || capture_outcome_ == "stopped")
				capture_outcome_ = "error";
			if (!capture_error_.isEmpty()) capture_error_ += '\n';
			capture_error_ += tr("Capture settings could not be restored: %1\nUse Connect to Device, Scan, and select the device again before another capture.")
				.arg(QString::fromUtf8(error.what()));
		}
	} catch (...) {
		const auto failure = std::current_exception();
		// If start() succeeded before an exception aborted run(), drain and tear
		// down the libsigrok session before restoring device limits/triggers.
		if (started && !ran) {
			try { device_->stop(); device_->run(); } catch (...) { }
		}
		window_extractor_.reset();
		try { restore(); } catch (const std::exception& error) {
			qWarning() << "Cannot restore finite stream settings:" << error.what();
		}
		std::rethrow_exception(failure);
	}
}

void Session::accept_stream_window(data::StreamWindows::Window&& window)
{
	// Temporarily swap capture_outcome_/capture_error_ to "complete" around
	// feed_in_frame_begin/end so record_segment_outcome() stamps each completed
	// window independently without clobbering the overall stream outcome.
	const auto outcome = capture_outcome(), error = capture_error();
	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		if (window.complete) { capture_outcome_ = "complete"; capture_error_.clear(); }
	}
	feed_in_frame_begin();
	const auto packet = device_manager_.context()->create_logic_packet(window.bytes.data(), window.bytes.size(),
		window_extractor_->unit_size());
	// Payload unitsize is stored separately from sample positions.
	feed_in_logic_payload(std::dynamic_pointer_cast<sigrok::Logic>(packet->payload()));
	set_segment_origin(window.origin);
	restore_segment_triggers({util::Timestamp(window.trigger_offset) / window_rate_});
	feed_in_frame_end();
	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		capture_outcome_ = outcome; capture_error_ = error;
	}
	if (window_extractor_->target_reached()) {
		window_target_stop_ = true;
		device_->stop();
	} else if (window.complete && !stop_requested()) {
		capture_series_progress(window_extractor_->completed() + 1, active_capture_count_);
		set_capture_state(AwaitingTrigger);
	}
}

void Session::free_unused_memory()
{
	for (const shared_ptr<data::SignalData>& data : all_signal_data_) {
		const vector< shared_ptr<data::Segment> > segments = data->segments();

		for (const shared_ptr<data::Segment>& segment : segments)
			segment->free_unused_memory();
	}
}

void Session::signal_new_segment()
{
	int new_segment_id = 0;

	if ((cur_logic_segment_ != nullptr) || !cur_analog_segments_.empty()) {

		// Determine new frame/segment number, assuming that all
		// signals have the same number of frames/segments
		if (cur_logic_segment_) {
			new_segment_id = logic_data_->get_segment_count() - 1;
		} else {
			shared_ptr<sigrok::Channel> any_channel =
				(*cur_analog_segments_.begin()).first;

			shared_ptr<data::SignalBase> base = signalbase_from_channel(any_channel);
			assert(base);

			shared_ptr<data::Analog> data(base->analog_data());
			assert(data);

			new_segment_id = data->get_segment_count() - 1;
		}
	}

	if (new_segment_id > highest_segment_id_) {
		highest_segment_id_ = new_segment_id;
		segment_sample_count_.emplace_back(0);
		new_segment(highest_segment_id_);
	}
}

void Session::signal_segment_completed()
{
	int segment_id = 0;

	for (const shared_ptr<data::SignalBase>& signalbase : signalbases_) {
		// We only care about analog and logic channels, not derived ones
		if (signalbase->type() == data::SignalBase::AnalogChannel) {
			segment_id = signalbase->analog_data()->get_segment_count() - 1;
			break;
		}

		if (signalbase->type() == data::SignalBase::LogicChannel) {
			segment_id = signalbase->logic_data()->get_segment_count() - 1;
			break;
		}
	}

	if (segment_id >= 0)
		segment_completed(segment_id);
}

#ifdef ENABLE_FLOW
bool Session::on_gst_bus_message(const Glib::RefPtr<Gst::Bus>& bus, const Glib::RefPtr<Gst::Message>& message)
{
	(void)bus;

	if ((message->get_source() == pipeline_) && \
		((message->get_message_type() == Gst::MESSAGE_EOS)))
		pipeline_done_cond_.notify_one();

	// TODO Also evaluate MESSAGE_STREAM_STATUS to receive error notifications

	return true;
}

Gst::FlowReturn Session::on_gst_new_sample()
{
	RefPtr<Gst::Sample> sample = sink_->pull_sample();
	RefPtr<Gst::Buffer> buf = sample->get_buffer();

	for (uint32_t block_id = 0; block_id < buf->n_memory(); block_id++) {
		RefPtr<Gst::Memory> buf_mem = buf->get_memory(block_id);
		Gst::MapInfo mapinfo;
		buf_mem->map(mapinfo, Gst::MAP_READ);

		shared_ptr<sigrok::Packet> logic_packet =
			sr_context->create_logic_packet(mapinfo.get_data(), buf->get_size(), 1);

		try {
			feed_in_logic(dynamic_pointer_cast<sigrok::Logic>(logic_packet->payload()));
		} catch (bad_alloc&) {
			out_of_memory_ = true;
			device_->stop();
			buf_mem->unmap(mapinfo);
			return Gst::FLOW_ERROR;
		}

		buf_mem->unmap(mapinfo);
	}

	return Gst::FLOW_OK;
}
#endif

void Session::feed_in_header()
{
	// Nothing to do here for now
}

void Session::feed_in_meta(shared_ptr<Meta> meta)
{
	for (auto& entry : meta->config()) {
		switch (entry.first->id()) {
		case SR_CONF_SAMPLERATE:
			if (active_window_mode_ && g_variant_get_uint64(entry.second.gobj()) != window_rate_)
				throw std::runtime_error("Source sample rate changed during continuous capture windows.");
			cur_samplerate_ = g_variant_get_uint64(entry.second.gobj());
			samplerate_changed();
			break;
#ifdef HAVE_SR_CONF_CAPTURE_STATUS
		case SR_CONF_CAPTURE_STATUS: {
			const QString outcome = QString::fromUtf8(g_variant_get_string(entry.second.gobj(), nullptr));
			{
				lock_guard<recursive_mutex> lock(data_mutex_);
				capture_outcome_ = outcome;
			}
			if (outcome == "disconnected" && dynamic_pointer_cast<devices::HardwareDevice>(device_))
				device_reconnect_needed_ = true;
			break;
		}
#endif
#ifdef HAVE_SR_CONF_CAPTURE_ERROR
		case SR_CONF_CAPTURE_ERROR: {
			lock_guard<recursive_mutex> lock(data_mutex_);
			capture_error_ = QString::fromUtf8(g_variant_get_string(entry.second.gobj(), nullptr));
			break;
		}
#endif
		default:
			qDebug() << "Received meta data key" << entry.first->id() << ", ignoring.";
			break;
		}
	}

	signals_changed();
}

void Session::feed_in_trigger()
{
	uint32_t segment_id = 0;  // Default segment when no frames are used
	util::Timestamp timestamp;

	{
		lock_guard<recursive_mutex> lock(data_mutex_);

		// The channel containing most samples should be most accurate
		uint64_t sample_count = 0;

		for (const shared_ptr<pv::data::SignalData>& d : all_signal_data_) {
			assert(d);
			uint64_t temp_count = 0;

			const vector< shared_ptr<pv::data::Segment> > segments =
				d->segments();
			for (const shared_ptr<pv::data::Segment> &s : segments)
				temp_count += s->get_sample_count();

			if (temp_count > sample_count)
				sample_count = temp_count;
		}

		if (frame_began_ && !cur_logic_segment_ && cur_analog_segments_.empty())
			sample_count = 0;

		// If a frame began, we'd ideally be able to use the highest segment ID for
		// the trigger. However, as new segments are only created when logic or
		// analog data comes in, this doesn't work if the trigger appears right
		// after the beginning of the frame, before any sample data.
		// For this reason, we use highest segment ID + 1 if no sample data came in
		// yet and the highest segment ID otherwise.
		if (frame_began_) {
			segment_id = highest_segment_id_;
			if (!cur_logic_segment_ && cur_analog_segments_.empty())
				segment_id++;
		}

		// TODO Create timestamp from segment start time + segment's current sample count
		timestamp = sample_count / get_samplerate();
		trigger_list_.emplace_back(segment_id, timestamp);
	}

	trigger_event(segment_id, timestamp);
}

void Session::feed_in_frame_begin()
{
	frame_began_ = true;
	acquisition_received_samples_ = false;
}

void Session::complete_active_segments_locked()
{
	if (cur_logic_segment_)
		cur_logic_segment_->set_complete();

	for (auto& entry : cur_analog_segments_)
		entry.second->set_complete();

	cur_logic_segment_.reset();
	cur_analog_segments_.clear();
}

void Session::feed_in_frame_end()
{
	if (!frame_began_)
		return;
	const bool has_data = cur_logic_segment_ || !cur_analog_segments_.empty();

	{
		lock_guard<recursive_mutex> lock(data_mutex_);
		complete_active_segments_locked();
	}

	frame_began_ = false;
	if (has_data) {
		record_segment_outcome();
		signal_segment_completed();
	}
}

void Session::feed_in_logic(shared_ptr<sigrok::Logic> logic)
{
	if (!active_window_mode_) { feed_in_logic_payload(std::move(logic)); return; }
	if (!logic->data_length() || !window_packet_error_.isEmpty()) return;
	if (!window_extractor_)
		window_extractor_.reset(new data::StreamWindows(logic->unit_size(), window_depth_, window_pre_, active_capture_count_,
			window_stages_, [this](data::StreamWindows::Window&& w) { accept_stream_window(std::move(w)); },
			[this] { return stop_requested(); }));
	if (logic->unit_size() != window_extractor_->unit_size())
		throw std::runtime_error("Source logic width changed during continuous capture windows.");
	window_extractor_->feed(logic->data_pointer(), logic->data_length());
}

void Session::feed_in_logic_payload(shared_ptr<sigrok::Logic> logic)
{
	if (logic->data_length() == 0) {
		qDebug() << "WARNING: Received logic packet with 0 samples.";
		return;
	}

	if (logic->unit_size() > 8)
		throw QString(tr("Can't handle more than 64 logic channels."));

	if (!cur_samplerate_)
		try {
			cur_samplerate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
		} catch (Error& e) {
			// Do nothing
		}

	{
		lock_guard<recursive_mutex> lock(data_mutex_);

		if (!logic_data_) {
			// The only reason logic_data_ would not have been created is
			// if it was not possible to determine the signals when the
			// device was created.
			update_signals();
		}

		if (!cur_logic_segment_) {
			// This could be the first packet after a trigger
			set_capture_state(Running);

			// Create a new data segment
			cur_logic_segment_ = make_shared<data::LogicSegment>(
				*logic_data_, logic_data_->get_segment_count(),
				logic->unit_size(), cur_samplerate_);
			logic_data_->push_segment(cur_logic_segment_);

			signal_new_segment();
		}

		cur_logic_segment_->append_payload(logic);
		acquisition_received_samples_ = true;

		segment_sample_count_[highest_segment_id_] =
			max(segment_sample_count_[highest_segment_id_], cur_logic_segment_->get_sample_count());
	}

	// Emit outside data_mutex_ to minimize lock contention with UI/decoder slots.
	data_received();
}

void Session::feed_in_analog(shared_ptr<sigrok::Analog> analog)
{
	acquisition_received_samples_ = analog->num_samples() > 0 || acquisition_received_samples_;
	if (analog->num_samples() == 0) {
		qDebug() << "WARNING: Received analog packet with 0 samples.";
		return;
	}

	if (!cur_samplerate_)
		try {
			cur_samplerate_ = device_->read_config<uint64_t>(ConfigKey::SAMPLERATE);
		} catch (Error& e) {
			// Do nothing
		}

	// Convert packet samples to float into our reusable scratch buffer BEFORE
	// acquiring data_mutex_ so UI repaints aren't blocked during conversion.
	const vector<shared_ptr<Channel>> channels = analog->channels();
	const size_t total_floats = static_cast<size_t>(analog->num_samples()) * channels.size();
	if (analog_feed_buffer_.size() < total_floats)
		analog_feed_buffer_.resize(total_floats);
	analog->get_data_as_float(analog_feed_buffer_.data());

	{
		lock_guard<recursive_mutex> lock(data_mutex_);

		bool sweep_beginning = false;

		if (signalbases_.empty())
			update_signals();

		float *channel_data = analog_feed_buffer_.data();
		for (auto& channel : channels) {
			shared_ptr<data::AnalogSegment> segment;

			// Try to get the segment of the channel
			const map< shared_ptr<Channel>, shared_ptr<data::AnalogSegment> >::
				iterator iter = cur_analog_segments_.find(channel);
			if (iter != cur_analog_segments_.end())
				segment = (*iter).second;
			else {
				// If no segment was found, this means we haven't
				// created one yet. i.e. this is the first packet
				// in the sweep containing this segment.
				sweep_beginning = true;

				// Find the analog data associated with the channel
				shared_ptr<data::SignalBase> base = signalbase_from_channel(channel);
				assert(base);

				shared_ptr<data::Analog> data(base->analog_data());
				assert(data);

				// Create a segment, keep it in the maps of channels
				segment = make_shared<data::AnalogSegment>(
					*data, data->get_segment_count(), cur_samplerate_);
				cur_analog_segments_[channel] = segment;

				// Push the segment into the analog data.
				data->push_segment(segment);

				signal_new_segment();
			}

			assert(segment);

			// Append the samples in the segment
			segment->append_interleaved_samples(channel_data++, analog->num_samples(),
				channels.size());

			segment_sample_count_[highest_segment_id_] =
				max(segment_sample_count_[highest_segment_id_], segment->get_sample_count());
		}

		if (sweep_beginning) {
			// This could be the first packet after a trigger
			set_capture_state(Running);
		}
	}

	// Emit outside data_mutex_ to minimize lock contention with UI/decoder slots.
	data_received();
}

void Session::data_feed_in(shared_ptr<sigrok::Device> device,
	shared_ptr<Packet> packet)
{
	(void)device;

	assert(device);
	assert(device == device_->device());
	assert(packet);

	try {
		switch (packet->type()->id()) {
		case SR_DF_HEADER:
			feed_in_header();
			break;

		case SR_DF_META:
			feed_in_meta(dynamic_pointer_cast<Meta>(packet->payload()));
			break;

		case SR_DF_TRIGGER:
			if (!active_window_mode_) feed_in_trigger();
			break;

		case SR_DF_LOGIC:
			feed_in_logic(dynamic_pointer_cast<Logic>(packet->payload()));
			break;

		case SR_DF_ANALOG:
			if (active_window_mode_) throw std::runtime_error("Analog packets cannot be used for digital Stream windows.");
			feed_in_analog(dynamic_pointer_cast<Analog>(packet->payload()));
			break;

		case SR_DF_FRAME_BEGIN:
			if (!active_window_mode_) feed_in_frame_begin();
			break;

		case SR_DF_FRAME_END:
			if (!active_window_mode_) feed_in_frame_end();
			break;

		case SR_DF_END:
			acquisition_end_received_ = true;
			if (active_window_mode_) break;
			if (series_frame_) { feed_in_frame_end(); break; }
			// Strictly speaking, this is performed when a frame end marker was
			// received, so there's no point doing this again. However, not all
			// devices use frames, and for those devices, we need to do it here.
			{
				lock_guard<recursive_mutex> lock(data_mutex_);
				complete_active_segments_locked();
			}
			break;

		default:
			break;
		}
	} catch (...) {
		// Never unwind through libsigrok's noexcept C datafeed trampoline.
		QString problem;
		try { throw; }
		catch (const bad_alloc&) { out_of_memory_ = true; problem = tr("Out of memory while receiving sample data."); }
		catch (const std::exception& error) { problem = QString::fromUtf8(error.what()); }
		catch (const QString& error) { problem = error; }
		catch (...) { problem = tr("Unexpected sample processing failure."); }
		{
			lock_guard<recursive_mutex> lock(data_mutex_);
			window_packet_error_ = problem;
			capture_outcome_ = "error";
			capture_error_ = problem;
		}
		try { device_->stop(); } catch (...) { qWarning() << "Failed to stop after a datafeed error."; }
	}
}

void Session::on_data_saved()
{
	data_saved_ = true;
}

#ifdef ENABLE_DECODE
void Session::on_new_decoders_selected(vector<const srd_decoder*> decoders)
{
	assert(decoders.size() > 0);

	shared_ptr<data::DecodeSignal> signal = add_decode_signal();

	if (signal)
		for (unsigned int i = 0; i < decoders.size(); i++) {
			const srd_decoder* d = decoders[i];
			signal->stack_decoder(d, !(i < decoders.size() - 1));
		}
}
#endif

} // namespace pv
