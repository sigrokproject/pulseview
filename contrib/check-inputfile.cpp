/*
 * InputFile resource and replay regression check. No hardware is accessed.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <pv/devices/inputfile.hpp>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <cstdio>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#endif

namespace {
unsigned failures = 0;

void check(bool pass, const char *name)
{
	std::printf("%s: %s\n", pass ? "PASS" : "FAIL", name);
	if (!pass)
		++failures;
}

// Observe the OS resource, independently of InputFile's internal ownership.
bool file_is_open(const QString &path)
{
#ifdef _WIN32
	const auto wide = path.toStdWString();
	HANDLE h = CreateFileW(wide.c_str(), GENERIC_READ, 0, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE) {
		CloseHandle(h);
		return false;
	}
	if (GetLastError() != ERROR_SHARING_VIOLATION)
		throw std::runtime_error("Exclusive-open resource probe failed");
	return true;
#elif defined(__linux__)
	for (const auto &entry : QDir("/proc/self/fd").entryInfoList(QDir::Files | QDir::System))
		if (entry.symLinkTarget() == path)
			return true;
	return false;
#else
#error This OS resource check supports Linux and Windows.
#endif
}

void write_file(const QString &path, const QByteArray &bytes)
{
	QFile f(path);
	if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly) || f.write(bytes) != bytes.size())
		throw std::runtime_error("Cannot create input fixture");
}
}

int main(int argc, char **argv) try
{
	QCoreApplication app(argc, argv);
	QTemporaryDir temp;
	if (!temp.isValid())
		throw std::runtime_error("Cannot create temporary directory");
	auto context = sigrok::Context::create();
	auto binary = context->input_formats().at("binary");
	const auto empty = temp.filePath("empty.bin");
	write_file(empty, {});
	unsigned rejected = 0;
	for (unsigned i = 0; i < 8; ++i) {
		pv::devices::InputFile device(context, empty.toStdString(), binary, {});
		try {
			device.open();
		} catch (const QString &error) {
			if (error == "Failed to read file")
				++rejected;
		}
		device.close();
	}
	check(rejected == 8 && !file_is_open(empty), "rejected empty imports release the file");

	QByteArray bytes(9 * 1024 * 1024 + 17, Qt::Uninitialized);
	for (int i = 0; i < bytes.size(); ++i)
		bytes[i] = char((i * 29U + (i >> 9)) & 255U);
	const auto closed = temp.filePath("closed.bin");
	write_file(closed, bytes);
	{
		pv::devices::InputFile device(context, closed.toStdString(), binary, {});
		device.open();
		check(file_is_open(closed), "OS resource probe sees an active import");
		device.close();
		check(!file_is_open(closed), "close before run releases the file");
	}
	const auto destroyed = temp.filePath("destroyed.bin");
	write_file(destroyed, bytes);
	{
		pv::devices::InputFile device(context, destroyed.toStdString(), binary, {});
		device.open();
	}
	check(!file_is_open(destroyed), "destruction before run releases the file");

	const auto replay = temp.filePath("replay.bin");
	write_file(replay, bytes);
	{
		pv::devices::InputFile device(context, replay.toStdString(), binary, {});
		device.open();
		QByteArray received;
		unsigned ends = 0;
		bool stop_early = false;
		device.session()->add_datafeed_callback([&](std::shared_ptr<sigrok::Device>,
			std::shared_ptr<sigrok::Packet> packet) {
			if (packet->type() == sigrok::PacketType::LOGIC) {
				auto logic = std::dynamic_pointer_cast<sigrok::Logic>(packet->payload());
				received.append(static_cast<const char *>(logic->data_pointer()), int(logic->data_length()));
				if (stop_early)
					device.stop();
			} else if (packet->type() == sigrok::PacketType::END) {
				++ends;
			}
		});
		for (unsigned i = 0; i < 2; ++i) {
			received.clear();
			ends = 0;
			device.start();
			device.run();
			check(received == bytes && ends == 1 && !file_is_open(replay),
				i ? "replay after EOF is byte exact and closes the file" :
				"normal import is byte exact and closes the file");
		}
		received.clear();
		ends = 0;
		stop_early = true;
		device.start();
		device.run();
		check(!received.isEmpty() && received.size() < bytes.size() &&
			bytes.startsWith(received) && ends == 1 && !file_is_open(replay),
			"Stop preserves the imported prefix and releases the file");
		received.clear();
		ends = 0;
		stop_early = false;
		device.start();
		device.run();
		check(received == bytes && ends == 1 && !file_is_open(replay),
			"replay after Stop is byte exact and closes the file");
		device.close();
	}
	return failures ? 1 : 0;
} catch (const QString &error) {
	std::fprintf(stderr, "%s\n", error.toUtf8().constData());
	return 2;
} catch (const std::exception &error) {
	std::fprintf(stderr, "%s\n", error.what());
	return 2;
}
