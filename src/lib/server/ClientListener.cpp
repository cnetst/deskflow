/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 - 2026 Deskflow Developers
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2004 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "server/ClientListener.h"
#include "server/Server.h"

#include "arch/Arch.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "common/Settings.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ipc/CoreIpc.h"
#include "net/IDataSocket.h"
#include "net/IListenSocket.h"
#include "net/ISocketFactory.h"
#include "net/SocketException.h"
#include "server/ClientProxy.h"
#include "server/ClientProxyUnknown.h"

#include <memory>

//
// ClientListener
//

ClientListener::ClientListener(
    const NetworkAddress &address, std::unique_ptr<ISocketFactory> socketFactory, IEventQueue *events,
    SecurityLevel securityLevel, bool activeConnect
)
    : m_socketFactory{std::move(socketFactory)},
      m_events(events),
      m_securityLevel(securityLevel),
      m_address(address),
      m_activeConnect(activeConnect)
{
  assert(m_socketFactory != nullptr);

  if (!m_activeConnect) {
    try {
      start();
    } catch (SocketAddressInUseException &) {
      cleanupListenSocket();
      m_socketFactory.reset();
      throw;
    } catch (BaseException &) {
      cleanupListenSocket();
      m_socketFactory.reset();
      throw;
    }
    LOG_VERBOSE("listening for clients");
  } else {
    LOG_INFO("reverse connection enabled; target client '%s:%d'", m_address.getHostname().c_str(), m_address.getPort());
  }
}

ClientListener::~ClientListener()
{
  stop();
  m_socketFactory.reset();
}

void ClientListener::setServer(Server *server)
{
  assert(server != nullptr);
  m_server = server;
  if (m_activeConnect && !m_stopped) {
    scheduleReconnect(0.05);
  }
}

void ClientListener::notifyClientDisconnected()
{
  if (!m_activeConnect || m_stopped) {
    return;
  }
  // m_server->getNumClients() includes the primary (server) computer itself, so <= 1 means no remote clients.
  if (m_server != nullptr && m_server->getNumClients() <= 1) {
    ipcSendConnectionState(deskflow::core::ConnectionState::Connecting);
    scheduleReconnect(2.0);
  }
}

ClientProxy *ClientListener::getNextClient()
{
  ClientProxy *client = nullptr;
  if (!m_waitingClients.empty()) {
    client = m_waitingClients.front();
    m_waitingClients.pop_front();
    m_events->removeHandler(EventTypes::ClientProxyDisconnected, client);
  }
  return client;
}

void ClientListener::start()
{
  m_listen = m_socketFactory->createListen(ARCH->getAddrFamily(m_address.getAddress()), m_securityLevel);

  // setup event handler
  m_events->addHandler(EventTypes::ListenSocketConnecting, m_listen, [this](const auto &) {
    handleClientConnecting();
  });

  // bind listen address
  LOG_VERBOSE("binding listen socket");
  m_listen->bind(m_address);
}

void ClientListener::stop()
{
  using enum EventTypes;
  m_stopped = true;
  cancelConnectTimer();
  cancelReconnectTimer();
  m_outboundSocket = nullptr;
  LOG_VERBOSE("stop listening for clients");

  // discard already connected clients
  for (auto index = m_newClients.begin(); index != m_newClients.end(); ++index) {
    ClientProxyUnknown *client = *index;
    m_events->removeHandler(ClientProxyUnknownSuccess, client);
    m_events->removeHandler(ClientProxyUnknownFailure, client);
    m_events->removeHandler(ClientProxyDisconnected, client);
    delete client;
  }

  // discard waiting clients
  ClientProxy *client = getNextClient();
  while (client != nullptr) {
    delete client;
    client = getNextClient();
  }

  if (m_listen != nullptr) {
    m_events->removeHandler(ListenSocketConnecting, m_listen);
    cleanupListenSocket();
  }
  cleanupClientSockets();
}

void ClientListener::removeUnknownClient(ClientProxyUnknown *unknownClient)
{
  if (unknownClient) {
    m_events->removeHandler(EventTypes::ClientProxyUnknownSuccess, unknownClient);
    m_events->removeHandler(EventTypes::ClientProxyUnknownFailure, unknownClient);
    m_newClients.erase(unknownClient);
    delete unknownClient;
  }
}

void ClientListener::handleClientConnecting()
{
  // accept client connection
  auto socket = m_listen->accept();

  if (!socket)
    return;

  auto rawSocketPointer = socket.release();
  m_clientSockets.insert(rawSocketPointer);

  m_events->addHandler(
      EventTypes::ClientListenerAccepted, rawSocketPointer->getEventTarget(),
      [this, rawSocketPointer](const auto &) { handleClientAccepted(rawSocketPointer); }
  );

  m_events->addHandler(
      EventTypes::ClientListenerDisconnectedOnAccept, rawSocketPointer->getEventTarget(),
      [this, rawSocketPointer](const auto &) {
        LOG_DEBUG("disconnected client before accept");
        removeClientSocket(rawSocketPointer);
      }
  );

  // When using non SSL, server accepts clients immediately, while SSL
  // has to call secure accept which may require retry
  if (m_securityLevel == SecurityLevel::PlainText) {
    m_events->addEvent(Event(EventTypes::ClientListenerAccepted, rawSocketPointer->getEventTarget()));
  }
}

void ClientListener::handleClientAccepted(IDataSocket *socket)
{
  LOG_INFO("accepted client connection");

  // filter socket messages, including a packetizing filter
  deskflow::IStream *stream = new PacketStreamFilter(m_events, socket, m_activeConnect);
  assert(m_server != nullptr);

  // create proxy for unknown client
  auto *client = new ClientProxyUnknown(stream, 30.0, m_server, m_events);

  m_newClients.insert(client);

  // watch for events from unknown client
  m_events->addHandler(EventTypes::ClientProxyUnknownSuccess, client, [this, client](const auto &) {
    handleUnknownClient(client);
  });
  m_events->addHandler(EventTypes::ClientProxyUnknownFailure, client, [this, client](const auto &) {
    auto *filter = dynamic_cast<StreamFilter *>(client->getStream());
    IDataSocket *rawSocket = nullptr;
    if (filter && !filter->adoptedStream()) {
      rawSocket = dynamic_cast<IDataSocket *>(filter->getStream());
    }
    removeUnknownClient(client);
    if (rawSocket) {
      removeClientSocket(rawSocket);
    }
    if (m_activeConnect && !m_stopped) {
      scheduleReconnect(2.0);
    }
  });
}

void ClientListener::handleUnknownClient(ClientProxyUnknown *unknownClient)
{
  // we should have the client in our new client list
  assert(m_newClients.count(unknownClient) == 1);

  // get the real client proxy and install it
  if (auto client = unknownClient->orphanClientProxy(); client) {
    // handshake was successful
    m_waitingClients.push_back(client);
    m_events->addEvent(Event(EventTypes::ClientListenerAccepted, this));

    // watch for client to disconnect while it's in our queue
    m_events->addHandler(EventTypes::ClientProxyDisconnected, client, [this, client](const auto &) {
      handleClientDisconnected(client);
    });
  } else {
    auto *stream = unknownClient->getStream();
    if (stream) {
      stream->close();
    }
  }

  // now finished with unknown client
  removeUnknownClient(unknownClient);
}

void ClientListener::handleClientDisconnected(ClientProxy *client)
{
  // find client in waiting clients queue
  for (WaitingClients::iterator i = m_waitingClients.begin(), n = m_waitingClients.end(); i != n; ++i) {
    if (*i == client) {
      m_waitingClients.erase(i);
      m_events->removeHandler(EventTypes::ClientProxyDisconnected, client);

      // pull out the socket before deleting the client so
      // we know which socket we no longer need
      auto *socket = m_activeConnect ? nullptr : static_cast<IDataSocket *>(client->getStream());
      delete client;
      if (socket != nullptr) {
        removeClientSocket(socket);
      }
      if (m_activeConnect && !m_stopped) {
        scheduleReconnect(2.0);
      }

      break;
    }
  }
}

void ClientListener::connectToClient()
{
  if (!m_activeConnect || m_stopped || m_outboundSocket != nullptr || !m_newClients.empty()) {
    return;
  }
  // m_server->getNumClients() includes the primary (server) computer itself, so > 1 means a remote client is connected.
  if (m_server != nullptr && m_server->getNumClients() > 1) {
    return;
  }

  try {
    // re-resolve client hostname on every attempt so internal DNS IP updates take effect automatically
    m_address.resolve();
    if (m_address.getAddress() == nullptr) {
      LOG_WARN("failed to resolve client address '%s'", m_address.getHostname().c_str());
      scheduleReconnect(2.0);
      return;
    }

    LOG_INFO(
        "connecting to client '%s' (%s:%i)", m_address.getHostname().c_str(),
        ARCH->addrToString(m_address.getAddress()).c_str(), m_address.getPort()
    );
    ipcSendConnectionState(deskflow::core::ConnectionState::Connecting);

    IDataSocket *socket = m_socketFactory->create(ARCH->getAddrFamily(m_address.getAddress()), m_securityLevel);
    if (const auto bindIface = Settings::value(Settings::Core::Interface).toString(); !bindIface.isEmpty()) {
      NetworkAddress bindAddress(bindIface.toStdString());
      bindAddress.resolve();
      socket->bind(bindAddress);
    }

    m_outboundSocket = socket;
    m_clientSockets.insert(socket);

    if (m_securityLevel == SecurityLevel::PlainText) {
      m_events->addHandler(EventTypes::DataSocketConnected, socket->getEventTarget(), [this, socket](const auto &) {
        handleOutboundConnected(socket);
      });
    } else {
      m_events->addHandler(EventTypes::ClientListenerAccepted, socket->getEventTarget(), [this, socket](const auto &) {
        handleOutboundConnected(socket);
      });
      m_events->addHandler(
          EventTypes::ClientListenerDisconnectedOnAccept, socket->getEventTarget(),
          [this, socket](const auto &) { handleOutboundFailed(socket, "TLS handshake failed"); }
      );
    }

    m_events->addHandler(
        EventTypes::DataSocketConnectionFailed, socket->getEventTarget(), [this, socket](const auto &e) {
          std::unique_ptr<IDataSocket::ConnectionFailedInfo> info(
              static_cast<IDataSocket::ConnectionFailedInfo *>(e.getData())
          );
          handleOutboundFailed(socket, info ? info->m_what : "connection failed");
        }
    );
    m_events->addHandler(EventTypes::SocketDisconnected, socket->getEventTarget(), [this, socket](const auto &) {
      handleOutboundFailed(socket, "disconnected before handshake completed");
    });

    cancelConnectTimer();
    m_connectTimer = m_events->newOneShotTimer(5.0, nullptr);
    m_events->addHandler(EventTypes::Timer, m_connectTimer, [this](const auto &) { handleOutboundTimeout(); });

    socket->connect(m_address);
  } catch (BaseException &e) {
    LOG_WARN("failed to connect to client '%s:%d': %s", m_address.getHostname().c_str(), m_address.getPort(), e.what());
    if (m_outboundSocket != nullptr) {
      auto *socket = m_outboundSocket;
      m_outboundSocket = nullptr;
      removeClientSocket(socket);
    }
    cancelConnectTimer();
    scheduleReconnect(2.0);
  }
}

void ClientListener::handleOutboundConnected(IDataSocket *socket)
{
  if (m_outboundSocket != socket) {
    return;
  }

  cancelConnectTimer();
  m_outboundSocket = nullptr;
  m_clientSockets.erase(socket);
  m_events->removeHandlers(socket->getEventTarget());

  handleClientAccepted(socket);
}

void ClientListener::handleOutboundFailed(IDataSocket *socket, const std::string &reason)
{
  if (m_outboundSocket != socket) {
    return;
  }

  cancelConnectTimer();
  m_outboundSocket = nullptr;
  removeClientSocket(socket);

  LOG_WARN(
      "failed to connect to client '%s:%d': %s", m_address.getHostname().c_str(), m_address.getPort(), reason.c_str()
  );
  if (!m_stopped) {
    scheduleReconnect(2.0);
  }
}

void ClientListener::handleOutboundTimeout()
{
  cancelConnectTimer();
  if (m_outboundSocket != nullptr) {
    auto *socket = m_outboundSocket;
    m_outboundSocket = nullptr;
    removeClientSocket(socket);
    LOG_WARN("timed out connecting to client '%s:%d'", m_address.getHostname().c_str(), m_address.getPort());
  }
  if (!m_stopped) {
    scheduleReconnect(2.0);
  }
}

void ClientListener::scheduleReconnect(double delaySeconds)
{
  if (!m_activeConnect || m_stopped || m_reconnectTimer != nullptr) {
    return;
  }
  m_reconnectTimer = m_events->newOneShotTimer(delaySeconds, nullptr);
  m_events->addHandler(EventTypes::Timer, m_reconnectTimer, [this](const auto &) {
    // Copy `this` to stack before cancelReconnectTimer() destroys this lambda closure.
    ClientListener *self = this;
    self->cancelReconnectTimer();
    self->connectToClient();
  });
}

void ClientListener::cancelReconnectTimer()
{
  if (m_reconnectTimer != nullptr) {
    m_events->removeHandler(EventTypes::Timer, m_reconnectTimer);
    m_events->deleteTimer(m_reconnectTimer);
    m_reconnectTimer = nullptr;
  }
}

void ClientListener::cancelConnectTimer()
{
  if (m_connectTimer != nullptr) {
    m_events->removeHandler(EventTypes::Timer, m_connectTimer);
    m_events->deleteTimer(m_connectTimer);
    m_connectTimer = nullptr;
  }
}

void ClientListener::removeClientSocket(IDataSocket *socket)
{
  m_clientSockets.erase(socket);
  m_events->removeHandlers(socket->getEventTarget());
  delete socket;
}

void ClientListener::cleanupListenSocket()
{
  delete m_listen;
  m_listen = nullptr;
}

void ClientListener::cleanupClientSockets()
{
  for (auto socket : m_clientSockets) {
    m_events->removeHandlers(socket->getEventTarget());
    delete socket;
  }
  m_clientSockets.clear();
}
