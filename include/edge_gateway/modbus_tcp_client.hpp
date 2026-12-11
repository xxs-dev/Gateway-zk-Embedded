#pragma once

#include <chrono>
#include <cstdint>
#include <cstddef>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "edge_gateway/interfaces.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway {

class ModbusTcpClient : public IModbusClient {
public:
    explicit ModbusTcpClient(TcpTransportConfig config, int maxRequestRegisters = 125, int requestGapMs = 0);
    ~ModbusTcpClient() override;

    void openTransportForStartup() { ensureConnected(); }
    void beginPriorityWrite() override;
    void endPriorityWrite() override;
    void enterTransaction();
    void leaveTransaction();

    std::vector<std::uint16_t> readCoils(int slave, int start, int count) override;
    std::vector<std::uint16_t> readDiscreteInputs(int slave, int start, int count) override;
    std::vector<std::uint16_t> readHoldingRegisters(int slave, int start, int count) override;
    std::vector<std::uint16_t> readInputRegisters(int slave, int start, int count) override;

    void writeSingleCoil(int slave, int address, bool value) override;
    void writeSingleCoil(int slave, int address, bool value, const BeforePhysicalWrite& beforeWrite) override;
    void writeSingleRegister(int slave, int address, std::uint16_t value, const BeforePhysicalWrite& beforeWrite) override;
    void writeMultipleRegisters(int slave, int address, const std::vector<std::uint16_t>& values,
                               const BeforePhysicalWrite& beforeWrite) override;
    void writeSingleRegister(int slave, int address, std::uint16_t value) override;
    void writeMultipleRegisters(
        int slave,
        int address,
        const std::vector<std::uint16_t>& values
    ) override;

private:
    std::vector<std::uint8_t> transact(
        int slave,
        std::uint8_t function,
        const std::vector<std::uint8_t>& pdu,
        const BeforePhysicalWrite& beforeWrite = BeforePhysicalWrite()
    );

    std::vector<std::uint16_t> executeRegisterRead(
        int slave,
        std::uint8_t function,
        int start,
        int count
    );
    std::vector<std::uint16_t> executeBitRead(
        int slave,
        std::uint8_t function,
        int start,
        int count
    );

    void ensureConnected();
    void disconnect();
    void configureSocketTimeouts() const;
    std::vector<std::uint8_t> readExact(
        std::size_t size,
        std::chrono::steady_clock::time_point deadline
    );
    // Waits for the first byte of a response header. False on a clean timeout (nothing received):
    // the stream is still frame-aligned and the connection is kept.
    bool waitForResponseStart(std::chrono::steady_clock::time_point deadline);
    void sendAll(
        const std::vector<std::uint8_t>& bytes,
        std::chrono::steady_clock::time_point deadline,
        const BeforePhysicalWrite& beforeWrite
    );

    TcpTransportConfig config_;
    int maxRequestRegisters_ = 125;
    int requestGapMs_ = 0;
    std::chrono::steady_clock::time_point nextRequestAt_{};
    std::uint16_t transactionId_ = 0;
    // Transactions that timed out cleanly on this connection; a late reply carrying one of these
    // ids is read and dropped instead of tearing the connection down.
    std::vector<std::uint16_t> abandonedTransactionIds_;
    int consecutiveTimeouts_ = 0;
    std::intptr_t socket_ = -1;
    std::mutex transactionMutex_;
    std::condition_variable transactionCv_;
    int activeTransactions_ = 0;
    int pendingPriorityWrites_ = 0;
    static thread_local int priorityContextDepth_;
};

}  // namespace edge_gateway
