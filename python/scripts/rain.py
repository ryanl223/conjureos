# Rain: catch the falling drops in the bucket. Miss five and it is over.
# Run it from the prompt with conjure.run('rain').
import conjure
import random

W, H = conjure.WIDTH, conjure.HEIGHT
SKY, DROP, BUCKET, TEXT, DIM = 0x0B0D14, 0x6FD3FF, 0xFF8A2A, 0xC8CCD8, 0x5A6072


def play():
    bucket = W // 2
    drops = []  # each is [x, y, speed]
    caught = missed = frame = 0
    while missed < 5:
        if conjure.key(conjure.KEY_ESC):
            break
        if conjure.key(conjure.KEY_LEFT) or conjure.key("a"):
            bucket -= 7
        if conjure.key(conjure.KEY_RIGHT) or conjure.key("d"):
            bucket += 7
        bucket = max(32, min(W - 32, bucket))

        frame += 1
        if frame % max(10, 40 - caught) == 0:
            drops.append([random.randint(10, W - 10), 0, 2 + caught / 12])

        falling = []
        for drop in drops:
            drop[1] += drop[2]
            if drop[1] >= H - 26 and abs(drop[0] - bucket) < 34:
                caught += 1
            elif drop[1] >= H:
                missed += 1
            else:
                falling.append(drop)
        drops = falling

        conjure.clear(SKY)
        for x, y, _ in drops:
            conjure.rect(x - 2, int(y) - 8, 4, 10, DROP)
        conjure.rect(bucket - 30, H - 24, 60, 16, BUCKET)
        conjure.rect(bucket - 26, H - 24, 52, 5, SKY)
        conjure.text(8, 4, "CAUGHT %d" % caught, TEXT)
        conjure.text(W - 104, 4, "MISSED %d/5" % missed, DIM)
        conjure.flip()
    return caught


score = play()
conjure.text_mode()
print("Rain: you caught", score, "drops.")
