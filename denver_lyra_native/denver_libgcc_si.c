/* Integer helpers without instructions in the OpenRISC branch delay slot. */
typedef unsigned int word;

static word divide(word dividend, word divisor, word *remainder)
{
    word quotient = 0;
    if (divisor) {
        word bit = 1;
        while (divisor <= (dividend >> 1)) {
            divisor <<= 1;
            bit <<= 1;
        }
        for (; bit; bit >>= 1, divisor >>= 1) {
            if (dividend >= divisor) {
                dividend -= divisor;
                quotient |= bit;
            }
        }
    }
    *remainder = dividend;
    return quotient;
}

word __mulsi3(word lhs, word rhs)
{
    word product = 0;
    while (rhs) {
        if (rhs & 1)
            product += lhs;
        lhs <<= 1;
        rhs >>= 1;
    }
    return product;
}

word __udivsi3(word dividend, word divisor)
{
    word remainder;
    return divide(dividend, divisor, &remainder);
}

word __umodsi3(word dividend, word divisor)
{
    word remainder;
    divide(dividend, divisor, &remainder);
    return remainder;
}

static word magnitude(int value)
{
    return value < 0 ? 0u - (word)value : (word)value;
}

int __divsi3(int dividend, int divisor)
{
    word remainder;
    const word quotient = divide(magnitude(dividend), magnitude(divisor), &remainder);
    return (int)((dividend < 0) != (divisor < 0) ? 0u - quotient : quotient);
}

int __modsi3(int dividend, int divisor)
{
    word remainder;
    divide(magnitude(dividend), magnitude(divisor), &remainder);
    return (int)(dividend < 0 ? 0u - remainder : remainder);
}
