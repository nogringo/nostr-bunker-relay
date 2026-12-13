#include "apps/relay/RateLimiter.h"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>

std::atomic<ConfigValues*> currentCfg;

namespace {

using Verdict = RateLimiter::Verdict;

uint64_t fakeNow = 1'000'000'000'000;
constexpr uint64_t SECOND = 1'000'000;

void expect(bool cond, std::string_view msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(EXIT_FAILURE);
    }
}

void setLimits(uint64_t ipPerMinute, uint64_t ipBurst, uint64_t strangersPerMinute, uint64_t strangersBurst) {
    auto *c = new ConfigValues(1);
    c->relay__rateLimit__ipPerMinute = ipPerMinute;
    c->relay__rateLimit__ipBurst = ipBurst;
    c->relay__rateLimit__strangersPerMinute = strangersPerMinute;
    c->relay__rateLimit__strangersBurst = strangersBurst;
    currentCfg = c;
}

std::unique_ptr<RateLimiter> newLimiter() {
    auto limiter = std::make_unique<RateLimiter>();
    limiter->getTimeUs = []{ return fakeNow; };
    return limiter;
}

// IPv4 addresses are stored as 4 bytes
std::string ip(uint32_t n) {
    std::string out(4, '\0');
    for (int i = 0; i < 4; i++) out[i] = char(n >> (24 - 8 * i));
    return out;
}

std::string ipv6(std::string_view first8, std::string_view last8) {
    return std::string(first8) + std::string(last8);
}

Bytes32 key(uint64_t n) {
    std::string out(32, '\0');
    ::memcpy(out.data(), &n, sizeof(n));
    return Bytes32(out);
}

void exhaustIp(RateLimiter &limiter, const std::string &addr) {
    for (int i = 0; limiter.allowRequest(addr, 0); i++) expect(i < 1'000'000, "IP budget never ran out");
}


void testIpBudgetRefills() {
    setLimits(60, 10, 0, 0);
    auto limiter = newLimiter();

    for (int i = 0; i < 10; i++) expect(limiter->allowRequest(ip(1), 100), "burst refused too early");
    expect(!limiter->allowRequest(ip(1), 100), "burst exceeded");
    expect(limiter->allowRequest(ip(2), 100), "another IP is limited");

    fakeNow += SECOND;
    expect(limiter->allowRequest(ip(1), 100), "budget didn't refill");
    expect(!limiter->allowRequest(ip(1), 100), "refilled more than one unit per second");

    expect(limiter->allowRequest(ip(3), 4096 * 9), "large message refused on a full budget");
    expect(!limiter->allowRequest(ip(3), 0), "large message didn't cost one unit per 4 KiB");
}

void testRequestPrepaysTwoReplies() {
    setLimits(60, 10, 0, 0);
    auto limiter = newLimiter();
    auto [client, signer] = std::pair(key(1), key(2));

    expect(limiter->allowRemoteSigningEvent(ip(1), client, signer, 100) == Verdict::Allowed, "request refused");
    exhaustIp(*limiter, ip(2));

    expect(limiter->allowRemoteSigningEvent(ip(2), signer, client, 100) == Verdict::Allowed, "first reply not prepaid");
    expect(limiter->allowRemoteSigningEvent(ip(2), signer, client, 100) == Verdict::Allowed, "second reply not prepaid");
    expect(limiter->allowRemoteSigningEvent(ip(2), signer, client, 100) == Verdict::IpLimited, "third reply was free");

    auto [otherClient, otherSigner] = std::pair(key(3), key(4));
    expect(limiter->allowRemoteSigningEvent(ip(3), otherClient, otherSigner, 100) == Verdict::Allowed, "request refused");
    expect(limiter->allowRemoteSigningEvent(ip(2), otherSigner, otherClient, 4096 * 2) == Verdict::IpLimited, "reply larger than twice the request was free");
}

void testStrangersAreRefundedWhenAnswered() {
    setLimits(60'000, 100'000, 60, 10);
    auto limiter = newLimiter();
    auto signer = key(1);

    for (uint32_t i = 0; i < 10; i++) {
        expect(limiter->allowRemoteSigningEvent(ip(100 + i), key(100 + i), signer, 10) == Verdict::Allowed, "stranger refused within the burst");
    }
    expect(limiter->allowRemoteSigningEvent(ip(110), key(110), signer, 10) == Verdict::RecipientLimited, "strangers burst exceeded");
    expect(limiter->allowRemoteSigningEvent(ip(110), key(110), key(2), 10) == Verdict::Allowed, "another recipient is limited");

    expect(limiter->allowRemoteSigningEvent(ip(1), signer, key(100), 10) == Verdict::Allowed, "answer refused");
    expect(limiter->allowRemoteSigningEvent(ip(111), key(111), signer, 10) == Verdict::Allowed, "answer didn't refund the stranger");
    expect(limiter->allowRemoteSigningEvent(ip(112), key(112), signer, 10) == Verdict::RecipientLimited, "answer refunded more than the stranger used");

    expect(limiter->allowRemoteSigningEvent(ip(100), key(100), signer, 10) == Verdict::Allowed, "known client is limited as a stranger");
}

void testSingleIpGetsHalfOfStrangersBudget() {
    setLimits(60'000, 100'000, 60, 10);
    auto limiter = newLimiter();
    auto signer = key(1);

    int fromOneIp = 0;
    while (limiter->allowRemoteSigningEvent(ip(200), key(1000 + fromOneIp), signer, 10) == Verdict::Allowed) {
        expect(++fromOneIp < 100, "single IP never limited");
    }
    expect(fromOneIp == 5, "single IP got " + std::to_string(fromOneIp) + " of the 10 units");

    for (uint32_t i = 0; i < 5; i++) {
        expect(limiter->allowRemoteSigningEvent(ip(300 + i), key(300 + i), signer, 10) == Verdict::Allowed, "other IPs can't reach the signer");
    }
    expect(limiter->allowRemoteSigningEvent(ip(310), key(310), signer, 10) == Verdict::RecipientLimited, "strangers burst exceeded");
}

void testIpKeys() {
    std::string net1("\x20\x01\x0d\xb8\x00\x00\x00\x01", 8);
    std::string net2("\x20\x01\x0d\xb8\x00\x00\x00\x02", 8);
    std::string mappedPrefix("\0\0\0\0\0\0\0\0\0\0\xff\xff", 12);

    expect(RateLimiter::getIpKey(ipv6(net1, "AAAAAAAA")) == RateLimiter::getIpKey(ipv6(net1, "BBBBBBBB")), "same /64 has two keys");
    expect(RateLimiter::getIpKey(ipv6(net1, "AAAAAAAA")) != RateLimiter::getIpKey(ipv6(net2, "AAAAAAAA")), "two /64 share a key");
    expect(RateLimiter::getIpKey(mappedPrefix + ip(7)) == ip(7), "IPv4-mapped address differs from IPv4");
    expect(RateLimiter::getIpKey(mappedPrefix + ip(7)) != RateLimiter::getIpKey(mappedPrefix + ip(8)), "IPv4-mapped addresses share a key");
}

void testRejectionsHaveTheirOwnBudget() {
    setLimits(60, 10, 0, 0);
    auto limiter = newLimiter();

    for (int i = 0; i < 10; i++) {
        expect(!limiter->hasTooManyRejections(ip(1)), "rejections limited too early");
        limiter->addRejection(ip(1), 100);
    }
    expect(limiter->hasTooManyRejections(ip(1)), "rejections never limited");
    expect(limiter->allowRequest(ip(1), 100), "rejections used the budget of accepted messages");

    limiter->addRejection(ip(2), 4096 * 100);
    fakeNow += 50 * SECOND;
    expect(limiter->hasTooManyRejections(ip(2)), "a large rejection was only partly counted");
}

void testStoredEventsAreAllOrNothing() {
    setLimits(60, 10, 0, 0);
    auto limiter = newLimiter();

    expect(limiter->allowStoredEvents(ip(1), 6, 0), "stored events refused on a full budget");
    expect(!limiter->allowStoredEvents(ip(1), 5, 0), "stored events sent beyond the budget");
    expect(limiter->allowStoredEvents(ip(1), 4, 0), "a refused query used some budget");
    expect(limiter->allowStoredEvents(ip(1), 0, 0), "a query without stored events was refused");

    expect(limiter->allowStoredEvents(ip(2), 1, 4096 * 100), "backlog larger than the burst can never be fetched");
    expect(!limiter->allowStoredEvents(ip(2), 1, 0), "backlog larger than the burst was free");
}

// Old conversations are forgotten after two generations, unless they are in use
void testConversationGenerations() {
    auto limiter = newLimiter();
    auto [client1, signer1, client2, signer2] = std::tuple(key(1), key(2), key(3), key(4));
    auto signerIp = ip(2);

    auto fill = [&](uint64_t &next, size_t count){
        setLimits(60, 1'000'000'000'000, 0, 0);
        for (size_t i = 0; i < count; i++, next += 2) limiter->allowRemoteSigningEvent(ip(9), key(next), key(next + 1), 10);
        setLimits(60, 10, 0, 0);
    };

    setLimits(60, 10, 0, 0);
    expect(limiter->allowRemoteSigningEvent(ip(1), client1, signer1, 100) == Verdict::Allowed, "request refused");
    expect(limiter->allowRemoteSigningEvent(ip(1), client2, signer2, 100) == Verdict::Allowed, "request refused");
    exhaustIp(*limiter, signerIp);

    uint64_t next = 1'000;
    fill(next, RateLimiter::MAX_CONVERSATIONS_PER_GENERATION);
    expect(limiter->allowRemoteSigningEvent(signerIp, signer1, client1, 100) == Verdict::Allowed, "conversation forgotten after one generation");

    fill(next, RateLimiter::MAX_CONVERSATIONS_PER_GENERATION);
    expect(limiter->allowRemoteSigningEvent(signerIp, signer2, client2, 100) == Verdict::IpLimited, "conversation remembered after two generations");
    expect(limiter->allowRemoteSigningEvent(signerIp, signer1, client1, 100) == Verdict::Allowed, "conversation in use was forgotten");
}

} // namespace

int main() {
    testIpBudgetRefills();
    testRequestPrepaysTwoReplies();
    testStrangersAreRefundedWhenAnswered();
    testSingleIpGetsHalfOfStrangersBudget();
    testIpKeys();
    testRejectionsHaveTheirOwnBudget();
    testStoredEventsAreAllOrNothing();
    testConversationGenerations();

    std::cout << "RateLimiter tests passed\n";
    return EXIT_SUCCESS;
}
