acc = 0
i = 0
while i < 5_000_000:
    acc = (acc + i * 3) % 1_000_000_007
    i += 1
print(acc)
