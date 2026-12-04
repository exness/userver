import asyncio
import random

import pytest
import websockets
from websockets.extensions.permessage_deflate import ClientPerMessageDeflateFactory

pytestmark = pytest.mark.usefixtures('service_client')


@pytest.mark.parametrize('compression', ['deflate', None])
@pytest.mark.parametrize('path, enabled', [('chat', True), ('duplex', False)])
async def test_negotiation_and_delivery(service_port, path, enabled, compression):
    async with websockets.connect(f'ws://localhost:{service_port}/{path}', compression=compression) as ws:
        negotiated = ws.response.headers.get('Sec-WebSocket-Extensions')
        if enabled and compression:
            assert set(negotiated.split('; ')) == {'permessage-deflate', 'server_no_context_takeover'}
        else:
            assert negotiated is None
        for message in (b'a' * 4096, b'x', b'', bytes(range(256))):
            await ws.send(message)
            assert await ws.recv() == message


@pytest.mark.parametrize('path', ['chat', 'handler-alt'])
async def test_partial_message_and_ping(service_port, path):
    async with websockets.connect(f'ws://localhost:{service_port}/{path}') as ws:
        assert 'permessage-deflate' in ws.response.headers['Sec-WebSocket-Extensions']
        one = 'αβ' * 4000
        two = 'δε' * 4000

        async def fragments():
            yield one
            # The pong proves that the server consumed the non-final data frame.
            await asyncio.wait_for(await ws.ping(b'mid-message'), timeout=5)
            yield two

        await ws.send(fragments())
        assert await ws.recv() == one + two


async def test_decoded_limit(service_port):
    async with websockets.connect(f'ws://localhost:{service_port}/chat') as ws:
        assert 'permessage-deflate' in ws.response.headers['Sec-WebSocket-Extensions']
        limit = 100000
        await ws.send(b'a' * limit)
        assert await ws.recv() == b'a' * limit
        await ws.send([b'a' * limit, b'b'])
        with pytest.raises(websockets.exceptions.ConnectionClosedError) as error:
            await ws.recv()
        assert error.value.rcvd.code == 1009


class WireFrames:
    def __init__(self):
        self.frames = []

    def encode(self, frame):
        return frame

    def decode(self, frame, *, max_size=None):
        self.frames.append((frame.opcode, frame.rsv1, len(frame.data)))
        return frame


async def test_compressed_wire_size(service_port):
    async with websockets.connect(f'ws://localhost:{service_port}/chat') as ws:
        wire = WireFrames()
        ws.protocol.extensions.append(wire)
        data = bytes(range(256)) * 20
        await ws.send(data)
        assert await ws.recv() == data
        assert wire.frames[0][1]
        assert len(wire.frames) > 1
        assert all(not rsv1 for _, rsv1, _ in wire.frames[1:])
        assert sum(size for _, _, size in wire.frames) < len(data)
        wire.frames.clear()
        await ws.send(b'x')
        assert await ws.recv() == b'x'
        assert wire.frames == [(websockets.frames.OP_BINARY, False, 1)]


@pytest.mark.parametrize('offered_bits, bits', [(None, 12), (10, 10), (15, 12)])
@pytest.mark.parametrize('require_reset', [False, True])
async def test_server_context_takeover(service_port, offered_bits, bits, require_reset):
    extension = ClientPerMessageDeflateFactory(server_max_window_bits=offered_bits, server_no_context_takeover=require_reset)
    async with websockets.connect(
        f'ws://localhost:{service_port}/handler-alt', extensions=[extension], compression=None,
    ) as ws:
        params = set(ws.response.headers['Sec-WebSocket-Extensions'].split('; '))
        assert ('server_no_context_takeover' in params) == require_reset
        assert 'client_no_context_takeover' not in params
        assert f'server_max_window_bits={bits}' in params
        wire = WireFrames()
        ws.protocol.extensions.append(wire)

        async def echo(data, compressed):
            wire.frames.clear()
            await ws.send(data)
            assert await ws.recv() == data
            assert wire.frames[0][1] == compressed
            assert all(not frame[1] for frame in wire.frames[1:])
            return sum(size for _, _, size in wire.frames)

        rng = random.Random(71)
        block = rng.randbytes(320)
        # Fill and wrap the negotiated window with compressed messages.
        await echo(b'x' * (1 << bits), True)
        first = await echo(block * 2, True)
        plain = rng.randbytes((1 << bits) + 32)
        await echo(plain, False)
        await echo(plain, False)
        await asyncio.wait_for(await ws.ping(b'ping'), timeout=5)
        again = await echo(block * 2, True)
        if require_reset:
            assert again == first
        else:
            assert again < first // 4


@pytest.mark.parametrize('client_reset', [False, True])
async def test_small_messages_share_context(service_port, client_reset):
    extension = ClientPerMessageDeflateFactory(client_no_context_takeover=client_reset)
    async with websockets.connect(
        f'ws://localhost:{service_port}/handler-alt', extensions=[extension], compression=None,
    ) as ws:
        params = ws.response.headers['Sec-WebSocket-Extensions'].split('; ')
        assert ('client_no_context_takeover' in params) == client_reset
        wire = WireFrames()
        ws.protocol.extensions.append(wire)
        message = '{"type":"heartbeat"}'
        sizes = []
        for _ in range(3):
            wire.frames.clear()
            # Without client_reset the repeated message refers to the previous one in the client context.
            await ws.send(message)
            assert await ws.recv() == message
            assert wire.frames[0][1]
            sizes.append(sum(size for _, _, size in wire.frames))
        # The first message seeds the server dictionary at a small loss, the next ones reuse it.
        assert sizes[0] <= len(message) + 2
        assert max(sizes[1:]) < len(message) // 2
