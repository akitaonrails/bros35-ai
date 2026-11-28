# Putting bros35-server on Google Cloud

bros35-server runs in a Docker container on a Google Cloud Compute Engine machine. The Always Free tier covers one
e2-micro machine per account (only in us-west1, us-central1 and us-east1); the server needs a few megabytes of
memory, so it can share that machine with another server. Check Google's current free-tier terms, and set a small
budget alert (Billing > Budgets & alerts) so any charge is caught at once.

Commands on your PC need the Google Cloud CLI (`gcloud`), signed in with `gcloud init`. The examples use a machine
named `my-server` in `us-central1-a`; put your own.

## 1. The machine and its ports

A new machine (skip this for one you already have, with Docker on it):

```bash
gcloud compute instances create my-server --zone=us-central1-a --machine-type=e2-micro --image-family=debian-12 --image-project=debian-cloud --boot-disk-size=30GB --boot-disk-type=pd-standard
gcloud compute ssh my-server --zone=us-central1-a --command="sudo apt-get update && sudo apt-get install -y docker.io"
```

Its ports: the game server on TCP 42400, the relay on 42401.

```bash
gcloud compute firewall-rules create bros35 --target-tags=bros35 --allow=tcp:42400-42401
gcloud compute instances add-tags my-server --zone=us-central1-a --tags=bros35
```

## 2. Build and start it

From the repository's root, the source the image is built from goes to the machine:

```bash
tar czf bros35-server-src.tgz server runtime/net/nexwire.c runtime/net/nexwire.h
gcloud compute scp bros35-server-src.tgz my-server:. --zone=us-central1-a
gcloud compute ssh my-server --zone=us-central1-a --command="rm -rf bros35-src && mkdir bros35-src && tar xzf bros35-server-src.tgz -C bros35-src && sudo docker build -t bros35-server:local -f bros35-src/server/cloud/Dockerfile bros35-src"
gcloud compute ssh my-server --zone=us-central1-a --command="sudo docker run -d --name bros35 --restart always --network host -v bros35-data:/data --log-opt max-size=10m --log-opt max-file=3 bros35-server:local"
```

It restarts by itself after a crash or a reboot of the machine. The players' recorded runs (what bots replay, so
their tiles move) live in the `bros35-data` volume and survive updates. A different lobby wait for players whose
game doesn't send one: put `--lobby-wait <seconds>` at the end of the `docker run` line.

## 3. Give players the address

```bash
gcloud compute instances describe my-server --zone=us-central1-a --format="get(networkInterfaces[0].accessConfigs[0].natIP)"
```

Players put it in the menu (F1 > Gameplay > Online > bros35 server). bros35's own default is
`ONLINE_SERVER_DEFAULT` in runtime/settings.h. Without a static IP the address can change when the machine is
stopped and started; a free dynamic DNS name pointed at it gives players one name that keeps working.

## Checking it

```bash
curl http://<address>:42400/status
python server/probe.py <address>
```

The first answers how many players wait for a match (`{"waiting":0}`); the second does the game's first
handshake and says whether the server answered. `sudo docker logs --tail 50 bros35` on the machine shows its log.

## Updating it

Repeat step 2, with `sudo docker rm -f bros35` before the `docker run`.

## Upkeep

- About once a month: check the machine is up and its disk isn't full.
- Traffic: a match costs about 10 to 20 kbit/s per player; Google's free tier includes a little outbound traffic a
  month, and more is billed.
- The game's connection isn't encrypted; there are no accounts or passwords to protect.
