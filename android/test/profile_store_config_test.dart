import 'dart:convert';

import 'package:flutter_test/flutter_test.dart';
import 'package:openppp2_mobile/models/config_profile.dart';
import 'package:openppp2_mobile/models/remote_subscription.dart';
import 'package:openppp2_mobile/services/profile_store.dart';
import 'package:shared_preferences/shared_preferences.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  const customProfileJson = '''
{
  "client": {
    "server": "ppp://node.example.com:20000/",
    "http-proxy": { "bind": "127.0.0.1", "port": 18080 },
    "socks-proxy": { "bind": "127.0.0.1", "port": 11080 }
  }
}
''';

  Map<String, dynamic> decodeEffective(
    String profileJson,
    Map<String, dynamic> options,
  ) {
    return jsonDecode(ProfileStore.effectiveJson(profileJson, options))
        as Map<String, dynamic>;
  }

  Map<String, dynamic> clientOf(Map<String, dynamic> root) {
    return Map<String, dynamic>.from(root['client'] as Map);
  }

  group('ProfileStore.effectiveJson corrupt profile JSON', () {
    test('throws FormatException instead of substituting the template node', () {
      expect(
        () => ProfileStore.effectiveJson('{not json', const {}),
        throwsA(isA<FormatException>()),
      );
    });

    test('throws FormatException when profile JSON is not an object', () {
      expect(
        () => ProfileStore.effectiveJson('["ppp://192.168.0.24:20000/"]', const {}),
        throwsA(
          isA<FormatException>().having(
            (e) => e.message,
            'message',
            contains('对象'),
          ),
        ),
      );
    });

    test('valid profile JSON keeps the configured server', () {
      final root = decodeEffective(customProfileJson, const {});
      expect(clientOf(root)['server'], 'ppp://node.example.com:20000/');
    });
  });

  group('ProfileStore.effectiveJson proxy ports', () {
    test('applies saved launch-option HTTP and SOCKS ports', () {
      final root = decodeEffective(customProfileJson, const {
        'httpProxyPort': 18081,
        'socksProxyPort': 11081,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['port'], 18081);
      expect((client['socks-proxy'] as Map)['port'], 11081);
    });

    test('preserves explicit profile JSON ports when options omit them', () {
      final root = decodeEffective(customProfileJson, const {});
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['port'], 18080);
      expect((client['socks-proxy'] as Map)['port'], 11080);
    });

    test('ignores invalid launch-option ports and keeps profile ports', () {
      final root = decodeEffective(customProfileJson, const {
        'httpProxyPort': 0,
        'socksProxyPort': 70000,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['port'], 18080);
      expect((client['socks-proxy'] as Map)['port'], 11080);
    });

    test('ignores fractional and non-finite launch-option ports', () {
      final fractional = decodeEffective(customProfileJson, const {
        'httpProxyPort': 65535.9,
        'socksProxyPort': 11080.5,
      });
      final fractionalClient = clientOf(fractional);
      expect((fractionalClient['http-proxy'] as Map)['port'], 18080);
      expect((fractionalClient['socks-proxy'] as Map)['port'], 11080);

      final nonFinite = decodeEffective(customProfileJson, {
        'httpProxyPort': double.nan,
        'socksProxyPort': double.infinity,
      });
      final nonFiniteClient = clientOf(nonFinite);
      expect((nonFiniteClient['http-proxy'] as Map)['port'], 18080);
      expect((nonFiniteClient['socks-proxy'] as Map)['port'], 11080);
    });

    test('accepts finite integral double launch-option ports', () {
      final root = decodeEffective(customProfileJson, const {
        'httpProxyPort': 18081.0,
        'socksProxyPort': 11081.0,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['port'], 18081);
      expect((client['socks-proxy'] as Map)['port'], 11081);
    });
  });

  group('ProfileStore.effectiveJson allowLan', () {
    test('proxy-only keeps loopback and custom ports even with allowLan', () {
      final root = decodeEffective(customProfileJson, const {
        'proxyOnly': true,
        'allowLan': true,
        'httpProxyPort': 18081,
        'socksProxyPort': 11081,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['bind'], '127.0.0.1');
      expect((client['socks-proxy'] as Map)['bind'], '127.0.0.1');
      expect((client['http-proxy'] as Map)['port'], 18081);
      expect((client['socks-proxy'] as Map)['port'], 11081);
    });

    test('keeps loopback bind in proxy-only mode when allowLan is false', () {
      final root = decodeEffective(customProfileJson, const {
        'proxyOnly': true,
        'allowLan': false,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['bind'], '127.0.0.1');
      expect((client['socks-proxy'] as Map)['bind'], '127.0.0.1');
    });

    test('binds LAN listeners when allowLan is true outside proxy-only mode', () {
      final root = decodeEffective(customProfileJson, const {
        'allowLan': true,
      });
      final client = clientOf(root);
      expect((client['http-proxy'] as Map)['bind'], '0.0.0.0');
      expect((client['socks-proxy'] as Map)['bind'], '0.0.0.0');
    });
  });

  group('ProfileStore.upsertSubscription launch options', () {
    const subscriptionUrl = 'https://example.com/sub.json';

    setUp(() async {
      SharedPreferences.setMockInitialValues({});
      final store = ProfileStore();
      await store.resetAll();
      final seeded = ConfigProfile(
        id: 'sub-node-1',
        name: 'HK 01',
        json: customProfileJson,
        subscriptionUrl: subscriptionUrl,
        subscriptionNodeId: 'hk-01',
        options: {
          'allowLan': true,
          'httpProxyPort': 18081,
          'socksProxyPort': 11081,
          'mtu': 1400,
          'dnsConfig': {
            'domestic': 'doh.pub',
            'foreign': 'cloudflare',
          },
        },
      );
      final prefs = await SharedPreferences.getInstance();
      await prefs.setString(
        'profiles_v2',
        jsonEncode([seeded.toMap()]),
      );
      await prefs.setString('active_profile_id', seeded.id);
    });

    test('merges partial node options onto saved launch options', () async {
      final store = ProfileStore();
      final changed = await store.upsertSubscription(
        url: subscriptionUrl,
        subscription: RemoteSubscriptionResult(
          name: 'Demo',
          profilePrefix: null,
          nodes: [
            RemoteSubscriptionNode(
              id: 'hk-01',
              name: 'HK 01 refreshed',
              subtitle: 'hk.example.com',
              flag: 'HK',
              json: customProfileJson.replaceAll(
                'node.example.com',
                'hk.example.com',
              ),
              options: const {
                'mtu': 1300,
                'dnsConfig': {'domestic': 'dns.alidns.com'},
              },
            ),
          ],
        ),
      );

      expect(changed, 1);
      final profiles = await store.getProfiles();
      expect(profiles, hasLength(1));
      final updated = profiles.single;
      expect(updated.name, 'HK 01 refreshed');
      expect(updated.options['allowLan'], isTrue);
      expect(updated.options['httpProxyPort'], 18081);
      expect(updated.options['socksProxyPort'], 11081);
      expect(updated.options['mtu'], 1300);
      final dns = Map<String, dynamic>.from(updated.options['dnsConfig'] as Map);
      expect(dns['domestic'], 'dns.alidns.com');
      expect(dns['foreign'], 'cloudflare');
    });

    test('keeps saved launch options when the refreshed node omits options',
        () async {
      final store = ProfileStore();
      await store.upsertSubscription(
        url: subscriptionUrl,
        subscription: const RemoteSubscriptionResult(
          name: 'Demo',
          profilePrefix: null,
          nodes: [
            RemoteSubscriptionNode(
              id: 'hk-01',
              name: 'HK 01',
              subtitle: '',
              flag: '',
              json: customProfileJson,
              options: {},
            ),
          ],
        ),
      );

      final updated = (await store.getProfiles()).single;
      expect(updated.options['allowLan'], isTrue);
      expect(updated.options['httpProxyPort'], 18081);
      expect(updated.options['mtu'], 1400);
    });
  });
}
