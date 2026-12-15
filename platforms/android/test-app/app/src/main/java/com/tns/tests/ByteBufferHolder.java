package com.tns.tests;

import java.nio.ByteBuffer;

public class ByteBufferHolder {
    private ByteBuffer held;

    public void hold(ByteBuffer buffer) {
        held = buffer;
    }

    public byte get(int index) {
        return held.get(index);
    }
}
