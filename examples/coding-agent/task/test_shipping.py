def failures(source):
    """Exercise a proposed version without changing the checkout."""
    module = {}
    exec(compile(source, "shipping.py", "exec"), module)
    shipping = module["shipping_cents"]
    cases = [(0, 599), (4999, 599), (5000, 0), (5001, 0), (10000, 0)]
    return [amount for amount, expected in cases if shipping(amount) != expected]


if __name__ == "__main__":
    with open("shipping.py") as file:
        failed = failures(file.read())
    if failed:
        raise SystemExit(f"wrong shipping fee for {failed}")
